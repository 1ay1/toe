// SPDX-License-Identifier: LGPL-2.0-or-later
// grapheme_test -- mode 2027: a cell is a grapheme cluster (UAX #29), as wide
// as the cluster asks. Flags, ZWJ families, skin tones, VS16/VS15, keycaps,
// conjuncts and combining marks each take ONE cell (or one wide pair), and
// resetting the mode brings back per-codepoint widths.
//
// With TOE_UCD_DIR set (a directory holding GraphemeBreakTest.txt), every
// case of the Unicode conformance file is checked too.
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
    if (!f) { std::printf("(no GraphemeBreakTest.txt in %s: conformance skipped)\n", dir); return; }
    std::string line;
    int cases = 0, bad = 0;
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
        bad += 0;
    }
    std::printf("GraphemeBreakTest: %d/%d\n", cases - bad, cases);
    ck(bad == 0, "UAX #29 conformance");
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

    if (fails == 0) std::printf("grapheme_test: all passed\n");
    return fails == 0 ? 0 : 1;
}
