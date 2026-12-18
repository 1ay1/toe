// SPDX-License-Identifier: MIT
// grapheme_test -- mode 2027: a cell is a grapheme cluster (UAX #29), as wide
// as the cluster asks. Flags, ZWJ families, skin tones, VS16/VS15, keycaps,
// conjuncts and combining marks each take ONE cell (or one wide pair), and
// resetting the mode brings back per-codepoint widths.
//
// The Unicode conformance file (tests/data/GraphemeBreakTest.txt, vendored)
// is checked twice: the rules alone (grapheme::State), and the SCREEN -- the
// clusters the cells actually hold after each case is printed, through every
// fast path put() takes (ASCII, may_continue, CJK). TOE_UCD_DIR overrides the
// directory it is read from.
#include "toe/term/grapheme.hpp"
#include "toe/term/screen.hpp"
#include "toe/vt/parser.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace toe;
using namespace toe::term;

static int fails = 0;
static void ck(bool ok, const char *n) { if (!ok) { std::printf("FAIL %s\n", n); ++fails; } }

static std::string feed_replies(Screen &s, const std::string &d) {
    vt::Parser p;
    std::string replies;
    p.feed(std::span<const char>{d.data(), d.size()}, [&](const vt::Action &a) {
        Cmds out;
        s.apply(a, out);
        for (const Cmd &c : out)
            if (const auto *w = std::get_if<WriteChild>(&c)) replies += w->bytes;
    });
    return replies;
}
static void feed(Screen &s, const std::string &d) { (void)feed_replies(s, d); }
static const Cell &at(const Screen &s, int r, int c) { return s.row(Row{r})[static_cast<std::size_t>(c)]; }
static int col(const Screen &s) { return s.cursor().col.get(); }

// One cluster, alone on a fresh line: its lead cell, its width, the marks
// it kept, and where the cursor went.
static void one(const char *name, const std::string &utf8, int width, std::size_t marks) {
    Screen s{Extent{20, 3}};
    feed(s, "\x1b[H" + utf8 + "|");
    const Cell &c = at(s, 0, 0);
    const bool ok = c.width == width && s.marks_of(c).size() == marks && at(s, 0, width).cp == U'|';
    if (!ok)
        std::printf("  %s: width %d (want %d), marks %zu (want %zu), next '%c'\n", name, int(c.width), width,
                    s.marks_of(c).size(), marks, char(at(s, 0, width).cp));
    ck(ok, name);
}

static void conformance(const char *dir) {
    std::ifstream f{std::string{dir} + "/GraphemeBreakTest.txt"};
    if (!f) { std::printf("FAIL no GraphemeBreakTest.txt in %s\n", dir); ++fails; return; }
    std::string line;
    int cases = 0, bad = 0, screen_cases = 0, screen_bad = 0;
    while (std::getline(f, line)) {
        line = line.substr(0, line.find('#'));
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        // "÷ 0020 × 0308 ÷ 000D ÷"
        std::vector<char32_t> cps;
        std::vector<bool> brk;   // brk[i]: a boundary before cps[i]
        std::istringstream in{line};
        std::string tok;
        bool pending = false;
        while (in >> tok) {
            if (tok == "\xC3\xB7") pending = true;           // ÷
            else if (tok == "\xC3\x97") pending = false;     // ×
            else { cps.push_back(static_cast<char32_t>(std::stoul(tok, nullptr, 16))); brk.push_back(pending); }
        }
        ++cases;
        grapheme::State st;
        bool ok = true;
        for (std::size_t i = 0; i < cps.size(); ++i) {
            if (i > 0 && st.breaks_before(cps[i]) != brk[i]) ok = false;
            st.feed(cps[i]);
        }
        if (!ok && ++bad <= 5) std::printf("  conformance: %s\n", line.c_str());

        // The same case on a screen. A terminal EXECUTES controls (CR, LF and
        // the rest of Control) rather than printing them, so a case holding
        // one isn't about the grid; neither is one that opens with a
        // codepoint of no width (an Extend, a ZWJ, a SpacingMark or a
        // Prepend-less zero-width mark at the start of a line has no cell of
        // its own -- it joins the cell left of the cursor, as
        // "mark joins the cell left of the cursor" checks).
        bool printable = !cps.empty() && (codepoint_width(cps[0]) > 0 || grapheme::props(cps[0]).gb == grapheme::Gb::Prepend);
        for (const char32_t c : cps) {
            const auto g = grapheme::props(c).gb;
            if (g == grapheme::Gb::Control || g == grapheme::Gb::CR || g == grapheme::Gb::LF) printable = false;
        }
        if (!printable) continue;
        ++screen_cases;
        // the expected clusters -- with toe's one departure: a cluster that
        // starts with a codepoint of no width that isn't a Prepend (a lone
        // Hangul vowel or final jamo) has no cell of its own and joins the
        // one before it, text kept (wcwidth counts it 0; a cell would put
        // every program that counts so one column off). Ghostty drops such
        // a codepoint outright.
        std::vector<std::u32string> want;
        for (std::size_t i = 0; i < cps.size(); ++i) {
            const bool own = i == 0 || (brk[i] && (codepoint_width(cps[i]) > 0 ||
                                                   grapheme::props(cps[i]).gb == grapheme::Gb::Prepend));
            if (own) want.emplace_back();
            want.back() += cps[i];
        }
        Screen s{Extent{200, 2}};
        std::string utf8 = "\x1b[H";
        for (const char32_t c : cps) {
            if (c < 0x80) utf8 += static_cast<char>(c);
            else if (c < 0x800) { utf8 += static_cast<char>(0xC0 | (c >> 6)); utf8 += static_cast<char>(0x80 | (c & 0x3F)); }
            else if (c < 0x10000) {
                utf8 += static_cast<char>(0xE0 | (c >> 12));
                utf8 += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
                utf8 += static_cast<char>(0x80 | (c & 0x3F));
            } else {
                utf8 += static_cast<char>(0xF0 | (c >> 18));
                utf8 += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
                utf8 += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
                utf8 += static_cast<char>(0x80 | (c & 0x3F));
            }
        }
        feed(s, utf8);
        std::vector<std::u32string> got;
        for (int c = 0; c < 200; ++c) {
            const Cell &cell = at(s, 0, c);
            if (cell.width == 0) continue;               // a wide glyph's spacer
            if (c >= s.cursor().col.get()) break;        // past what was printed
            std::u32string k(1, cell.cp);
            const auto m = s.marks_of(cell);
            k.append(m.begin(), m.end());
            got.push_back(std::move(k));
        }
        if (got != want && ++screen_bad <= 80) {
            std::printf("  screen: %s\n    got  ", line.c_str());
            for (const auto &k : got) {
                std::printf("[");
                for (const char32_t c : k) std::printf(" %04X", static_cast<unsigned>(c));
                std::printf(" ]");
            }
            std::printf("\n");
        }
    }
    std::printf("GraphemeBreakTest: %d/%d (rules), %d/%d (screen)\n", cases - bad, cases,
                screen_cases - screen_bad, screen_cases);
    ck(bad == 0, "UAX #29 conformance");
    ck(screen_bad == 0, "UAX #29 conformance, as the screen clusters it");
    ck(screen_cases > 350, "the screen saw every printable case of the corpus");
}

int main() {
    one("plain letter", "a", 1, 0);
    one("e + acute", "e\u0301", 1, 1);
    one("a + diaeresis + low line", "a\u0308\u0332", 1, 2);
    one("flag (two regional indicators)", "\U0001F1FA\U0001F1F8", 2, 1);
    one("ZWJ family", "\U0001F468\u200D\U0001F469\u200D\U0001F467", 2, 4);
    one("skin tone", "\U0001F44D\U0001F3FD", 2, 1);
    one("heart + VS16 widens", "\u2764\uFE0F", 2, 1);
    one("cloud + VS15 stays narrow", "\u2601\uFE0E", 1, 1);
    one("grinning face + VS15 narrows", "\U0001F600\uFE0E", 1, 1);
    one("keycap", "1\uFE0F\u20E3", 2, 2);
    one("devanagari conjunct (GB9c)", "\u0915\u094D\u0937", 1, 2);
    one("hangul jamo L V T", "\u1100\u1161\u11A8", 2, 2);
    one("CJK", "\u6F22", 2, 0);
    one("rainbow flag", "\U0001F3F3\uFE0F\u200D\U0001F308", 2, 3);

    {   // two flags in a row are two clusters (GB12/13: pairs)
        Screen s{Extent{20, 3}};
        feed(s, "\x1b[H\U0001F1FA\U0001F1F8\U0001F1EC\U0001F1E7");
        ck(at(s, 0, 0).width == 2 && at(s, 0, 2).width == 2 && at(s, 0, 2).cp == U'\U0001F1EC' && col(s) == 4,
           "two flags, two wide cells");
    }
    {   // VS16 at the right margin: no room for the picture, the cell stays narrow
        Screen s{Extent{5, 3}};
        feed(s, "\x1b[Habcd\u2764\uFE0F");
        ck(at(s, 0, 4).cp == U'\u2764' && at(s, 0, 4).width == 1, "VS16 in the last column stays narrow");
    }
    {   // VS16 one before the margin: widens into it, and the next glyph wraps
        Screen s{Extent{5, 3}};
        feed(s, "\x1b[Habc\u2764\uFE0Fx");
        ck(at(s, 0, 3).width == 2 && at(s, 0, 4).width == 0 && at(s, 1, 0).cp == U'x', "VS16 widens to the margin, then wraps");
    }
    {   // VS16 over existing text: the cell it grows into is replaced
        Screen s{Extent{20, 3}};
        feed(s, "\x1b[HXYZ\x1b[H\u2764\uFE0F");
        ck(at(s, 0, 0).width == 2 && at(s, 0, 1).width == 0 && at(s, 0, 2).cp == U'Z' && col(s) == 2,
           "VS16 widening over text");
    }
    {   // a cursor move ends nothing the rules don't: a mark after CUP joins the cell left of it
        Screen s{Extent{20, 3}};
        feed(s, "\x1b[Hab\x1b[1;2H\u0301");
        ck(s.marks_of(at(s, 0, 0)).size() == 1 && at(s, 0, 1).cp == U'b', "mark joins the cell left of the cursor");
    }
    {   // mode 2027 reported honestly, and resettable
        Screen s{Extent{20, 3}};
        ck(feed_replies(s, "\x1b[?2027$p") == "\x1b[?2027;1$y", "DECRQM 2027: set by default");
        feed(s, "\x1b[?2027l");
        ck(feed_replies(s, "\x1b[?2027$p") == "\x1b[?2027;2$y", "DECRQM 2027: reset");
        feed(s, "\x1b[H\U0001F1FA\U0001F1F8|");
        ck(at(s, 0, 0).width == 2 && at(s, 0, 2).width == 2 && at(s, 0, 4).cp == U'|', "2027 off: each indicator its own cells");
        feed(s, "\x1b[2;1H\u2764\uFE0F|");
        ck(at(s, 1, 0).width == 1 && at(s, 1, 1).cp == U'|', "2027 off: VS16 adds no width");
        feed(s, "\x1b[?2027h\x1b[3;1H\U0001F1FA\U0001F1F8|");
        ck(at(s, 2, 0).width == 2 && at(s, 2, 2).cp == U'|', "2027 on again");
    }
    {   // many distinct clusters: past the old 255-entry table
        Screen s{Extent{80, 3}};
        std::string all;
        for (int i = 0; i < 600; ++i) {
            all += "\x1b[H";
            const char32_t a = 0x0300 + static_cast<char32_t>(i % 100), b = 0x0300 + static_cast<char32_t>(i / 100);
            auto put = [&](char32_t c) {
                all += static_cast<char>(0xC0 | (c >> 6));
                all += static_cast<char>(0x80 | (c & 0x3F));
            };
            all += 'e';
            put(a);
            put(b);
        }
        feed(s, all);
        ck(s.marks_of(at(s, 0, 0)).size() == 2, "the 600th distinct cluster still keeps its marks");
    }

    if (const char *dir = std::getenv("TOE_UCD_DIR")) conformance(dir);
    else conformance(TOE_TEST_DATA);

    if (fails == 0) std::printf("grapheme_test: all passed\n");
    return fails == 0 ? 0 : 1;
}
