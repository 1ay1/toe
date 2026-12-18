// SPDX-License-Identifier: LGPL-2.0-or-later
//
// The parser's UTF-8 run path (Parser::utf8_fast -> Screen::put_text) is an
// optimisation, never a behaviour: whatever the bytes, a screen fed them in
// big chunks (runs decoded in one pass, written in bulk) must end up cell for
// cell the screen fed them one byte at a time (every scalar through the state
// machine and put()). Random streams mix the cases the fast path hands back:
// marks, joiners, flags, jamo, VS16, malformed and truncated UTF-8, C1 sent
// as text, wide glyphs at the margin, insert mode, left/right margins,
// autowrap off, mode 2027 off, colours, links, erases.

#include "toe/term/update.hpp"

#include <cstdio>
#include <random>
#include <string>

using namespace toe;

namespace {

int failures = 0;

void utf8(std::string &o, char32_t c) {
    if (c < 0x80) o += static_cast<char>(c);
    else if (c < 0x800) { o += static_cast<char>(0xC0 | (c >> 6)); o += static_cast<char>(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) {
        o += static_cast<char>(0xE0 | (c >> 12));
        o += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        o += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        o += static_cast<char>(0xF0 | (c >> 18));
        o += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        o += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        o += static_cast<char>(0x80 | (c & 0x3F));
    }
}

std::string stream(std::mt19937 &rng, int tokens, int cols, int rows) {
    static constexpr char32_t kText[] = {
        U'漢', U'字', U'か', U'な', U'中', U'文', U'─', U'│', U'┌', U'┐', U'█', U'▒', U'é', U'ß', U'λ', U'Ж',
        U'→', U'★', U'\uFF21', U'\u00A0', U'\u3000', U'가', U'힣', U'\u2028', U'\U0001F600', U'\U0001F44D',
        U'\U0001F1EF', U'\U0001F1F5', U'\u0301', U'\u0308', U'\u200D', U'\uFE0F', U'\uFE0E', U'\U0001F3FD',
        U'\u1100', U'\u1161', U'\u11A8', U'\u0915', U'\u094D', U'\u0937', U'\u0E01', U'\u0E33', U'\U0002A6D6',
        U'\uE0B0', U'\U000F0001', U'\u0600', U'\u00AD', U'\u200B', U'\U0001F468', U'\U0001F469', U'#', U'1',
    };
    std::uniform_int_distribution<int> pick(0, 99);
    std::string s;
    for (int t = 0; t < tokens; ++t) {
        const int k = pick(rng);
        if (k < 45 && rng() % 3 == 0) {   // a long run of three-byte text (the SIMD decoder's), edges and all
            static constexpr char32_t kWide[] = {U'漢', U'字', U'가', U'각', U'힣', U'\u1161', U'\u11A8', U'か', U'─',
                                                 U'\u0800', U'\uD7FF', U'\uE000', U'\uFFFD', U'\u200D', U'\u0915'};
            const int n = 16 + static_cast<int>(rng() % 60);
            for (int i = 0; i < n; ++i) {
                if (rng() % 40 == 0) {   // overlong / surrogate, shaped like the rest
                    static const char *bad3[] = {"\xE0\x80\x80", "\xE0\x9F\xBF", "\xED\xA0\x80", "\xED\xBF\xBF", "\xE4\x80"};
                    s += bad3[rng() % std::size(bad3)];
                } else {
                    utf8(s, kWide[rng() % std::size(kWide)]);
                }
            }
        } else if (k < 45) {   // a run of text
            const int n = 1 + static_cast<int>(rng() % 40);
            for (int i = 0; i < n; ++i) utf8(s, kText[rng() % std::size(kText)]);
        } else if (k < 55) {
            s += "ab cd";
        } else if (k < 60) {
            s += "\r\n";
        } else if (k < 64) {   // malformed: stray continuation, overlong, surrogate, > U+10FFFF, C1
            static const char *bad[] = {"\x80", "\xC0\xAF", "\xE0\x80\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80",
                                        "\xF5", "\xC2\x85", "\xC2\x9B", "\xE6\xBC", "\xF0\x9F\x98", "\xFF"};
            s += bad[rng() % std::size(bad)];
        } else if (k < 72) {   // cursor anywhere
            s += "\x1b[" + std::to_string(1 + rng() % rows) + ";" + std::to_string(1 + rng() % cols) + "H";
        } else if (k < 75) {
            s += (rng() % 2) ? "\x1b[4h" : "\x1b[4l";   // IRM
        } else if (k < 78) {
            if (rng() % 3 == 0) s += "\x1b[?69l";
            else s += "\x1b[?69h\x1b[" + std::to_string(1 + rng() % (cols / 2)) + ";" +
                      std::to_string(cols / 2 + 1 + rng() % (cols / 2)) + "s";
        } else if (k < 80) {
            s += (rng() % 2) ? "\x1b[?7l" : "\x1b[?7h";   // DECAWM
        } else if (k < 82) {
            s += (rng() % 2) ? "\x1b[?2027l" : "\x1b[?2027h";
        } else if (k < 88) {
            s += "\x1b[" + std::to_string(31 + rng() % 7) + ";" + std::to_string(41 + rng() % 7) + "m";
        } else if (k < 90) {
            s += "\x1b[0m";
        } else if (k < 92) {
            s += (rng() % 2) ? "\x1b]8;;https://x.test/\x1b\\" : "\x1b]8;;\x1b\\";
        } else if (k < 94) {
            s += "\x1b[K";
        } else if (k < 96) {
            s += "\x1b[" + std::to_string(1 + rng() % 4) + "@";   // ICH
        } else if (k < 98) {
            s += "\x1b(0qx\x1b(B";   // DEC graphics, then back
        } else {
            s += "\x1b[" + std::to_string(1 + rng() % 3) + "b";   // REP
        }
    }
    return s;
}

bool same(const term::Model &a, const term::Model &b, std::string &why) {
    const auto &A = a.screen, &B = b.screen;
    if (A.cursor().row.get() != B.cursor().row.get() || A.cursor().col.get() != B.cursor().col.get()) {
        why = "cursor";
        return false;
    }
    if (A.history_rows() != B.history_rows()) { why = "history"; return false; }
    for (std::int32_t r = 0; r < A.size().rows; ++r) {
        const auto ra = A.row(Row{r}), rb = B.row(Row{r});
        const std::int64_t abs = static_cast<std::int64_t>(A.history_rows()) + r;
        if (A.wrapped_abs(abs) != B.wrapped_abs(abs)) { why = "wrap flag, row " + std::to_string(r); return false; }
        for (std::size_t c = 0; c < ra.size(); ++c) {
            const term::Cell &x = ra[c], &y = rb[c];
            if (x.cp != y.cp || !(x.pen == y.pen) || x.width != y.width || x.link != y.link ||
                A.marks_of(x) != B.marks_of(y)) {
                why = "cell " + std::to_string(r) + "," + std::to_string(c) + ": U+" + std::to_string(x.cp) + "/w" +
                      std::to_string(x.width) + " vs U+" + std::to_string(y.cp) + "/w" + std::to_string(y.width);
                return false;
            }
        }
    }
    return true;
}

} // namespace

int main() {
    int cases = 0;
    for (std::uint32_t seed = 1; seed <= 1500; ++seed) {
        std::mt19937 rng(seed);
        const int cols = 4 + static_cast<int>(rng() % 60), rows = 2 + static_cast<int>(rng() % 12);
        const std::string s = stream(rng, 60 + static_cast<int>(rng() % 200), cols, rows);
        term::Config cfg;
        term::Model fast{cfg, Extent{cols, rows}}, slow{cfg, Extent{cols, rows}};
        // Big random chunks: runs mostly whole, sometimes cut mid-sequence.
        for (std::size_t at = 0; at < s.size();) {
            const std::size_t n = std::min(s.size() - at, static_cast<std::size_t>(1 + rng() % 400));
            (void)term::feed_output(fast, std::string_view{s}.substr(at, n));
            at += n;
        }
        for (const char ch : s) (void)term::feed_output(slow, std::string_view{&ch, 1});
        std::string why;
        ++cases;
        if (!same(fast, slow, why)) {
            std::printf("FAIL seed %u (%dx%d): %s\n", seed, cols, rows, why.c_str());
            if (++failures > 5) break;
        }
    }
    if (failures) return 1;
    std::printf("text_run: %d streams, bulk == byte at a time\n", cases);
    return 0;
}
