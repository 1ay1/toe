// SPDX-License-Identifier: LGPL-2.0-or-later
// widechar_test — exhaustive correctness for double-width (CJK/emoji) cells.
// A wide glyph occupies a LEAD cell (width 2) + a SPACER (width 0). Overwriting
// either half must dissolve the whole pair, or an orphan lead/spacer lingers and
// renders as a gap or stale glyph ("missing second column", "weird text").
#include "toe/term/screen.hpp"
#include "toe/term/width.hpp"
#include "toe/term/grapheme.hpp"
#include "toe/vt/parser.hpp"
#include <cstdio>
#include <string>

using namespace toe;
using namespace toe::term;

static int fails = 0;
static void ck(bool ok, const char *n) { if (!ok) { std::printf("FAIL %s\n", n); ++fails; } }

static void feed(Screen &s, vt::Parser &p, const std::string &d) {
    p.feed(std::span<const char>{d.data(), d.size()},
           [&](const vt::Action &a) { Cmds out; s.apply(a, out); });
}
static const Cell &at(const Screen &s, int r, int c) { return s.row(Row{r})[static_cast<std::size_t>(c)]; }

// codepoint_width correctness for the characters that commonly break alignment.
static void width_table_checks() {
    auto w = [](char32_t c) { return codepoint_width(c); };
    {   // Screen::put_text takes these ranges as wide without the tables: they must agree
        bool cjk = true, hangul = true;
        for (char32_t c = 0x4E00; c <= 0x9FFF; ++c) cjk = cjk && w(c) == 2 && !grapheme::may_continue(c);
        for (char32_t c = 0xAC00; c <= 0xD7A3; ++c) hangul = hangul && w(c) == 2;
        ck(cjk, "CJK Unified Ideographs: all wide, none continues a cluster");
        ck(hangul, "Hangul syllables: all wide");
        // and a syllable never continues a syllable (GB6-8)
        ck(!grapheme::continues(0xAC00, {}, 0xAC00) && !grapheme::continues(0xAC01, {}, 0xAC00) &&
               !grapheme::continues(0xD7A3, {}, 0xAC01),
           "syllable after syllable: a new cluster");
    }
    // ASCII + Latin: width 1.
    ck(w('A') == 1 && w('~') == 1 && w(0x00E9) == 1, "ascii/latin width 1");
    // Combining marks + ZWJ + VS16: width 0.
    ck(w(0x0301) == 0 && w(0x200D) == 0 && w(0xFE0F) == 0, "combining/zwj/vs16 width 0");
    // Symbols / dingbats that are NARROW (were wrongly wide): check/cross/star/
    // arrow/bullet/ellipsis/box-drawing/powerline must be width 1.
    for (char32_t c : {U'\u2713', U'\u2717', U'\u2605', U'\u2794', U'\u2022',
                       U'\u2026', U'\u2500', U'\u2502', U'\u256d', U'\u25b6',
                       U'\u2699', U'\u26a0'})
        ck(w(c) == 1, "narrow symbol/dingbat width 1");
    // Genuinely wide: CJK, Hangul, fullwidth, and emoji.
    for (char32_t c : {U'\u6f22', U'\uac00', U'\uff21', U'\U0001F600', U'\U0001F680',
                       U'\u26a1', U'\u2705', U'\u2728', U'\u2b50'})
        ck(w(c) == 2, "wide CJK/emoji width 2");
    // More scripts + planes (robustness across the whole range):
    ck(w(0x0000) == 0 && w(0x001B) == 0 && w(0x007F) == 0, "controls width 0");
    ck(w(0x00AD) == 1, "soft hyphen width 1");
    ck(w(0x200B) == 0 && w(0x200D) == 0 && w(0x2060) == 0, "zwsp/zwj/wj width 0");
    ck(w(0x0301) == 0 && w(0x064B) == 0 && w(0x0E31) == 0, "combining marks (latin/arabic/thai) width 0");
    ck(w(0x1100) == 2 && w(0x11A8) == 0, "hangul jamo lead wide, tail zero");
    ck(w(0x2E80) == 2 && w(0x3000) == 2, "CJK radicals + ideographic space wide");
    ck(w(0x1F1E6) == 2, "regional indicator (flag) wide");
    ck(w(0x1F3FB) == 2, "emoji skin-tone modifier wide");
    ck(w(0x20000) == 2 && w(0x2FA1D) == 2, "CJK ext-B/compat astral wide");
    ck(w(0xE0000) == 0 || w(0xE0000) == 1, "tag chars (0-or-1, not garbage)");
    ck(w(0x0041) == 1 && w(0x05D0) == 1 && w(0x0905) == 1, "latin/hebrew/devanagari base width 1");
}

int main() {
    width_table_checks();

    // Erases, inserts and deletes that cut a wide glyph take it whole: no
    // half glyph (a lead without its spacer, a spacer without its lead) is
    // ever left on a row. Found by screen_fuzz: EL from a spacer kept the lead.
    {
        const auto whole = [](const Screen &s, const char *name) {
            const auto row = s.row(Row{0});
            bool ok = true;
            for (std::size_t c = 0; c < row.size(); ++c) {
                if (row[c].width == 2 && c + 1 < row.size()) ok = ok && row[c + 1].width == 0;
                if (row[c].width == 0) ok = ok && c > 0 && row[c - 1].width == 2;
            }
            ck(ok, name);
        };
        const struct { const char *in, *name; } cases[] = {
            {"\xe4\xb8\xad\b\x1b[K", "EL 0 from a spacer takes its lead"},
            {"\xe4\xb8\xad\b\x1b[1K", "EL 1 to a spacer takes the glyph"},
            {"ab\xe4\xb8\xad\x1b[1;3H\x1b[1K", "EL 1 ending on a lead takes its spacer"},
            {"\xe4\xb8\xad\b\x1b[X", "ECH on a spacer takes its lead"},
            {"a\xe4\xb8\xad\x1b[1;2H\x1b[X", "ECH 1 on a lead takes its spacer"},
            {"\xe4\xb8\xad\b\x1b[2@", "ICH at a spacer splits nothing"},
            {"\xe4\xb8\xad\b\x1b[P", "DCH at a spacer leaves no lone lead"},
            {"a\xe4\xb8\xad\x1b[1;1H\x1b[2P", "DCH that eats a lead leaves no lone spacer"},
            {"\x1b[1;9H\xe4\xb8\xad\x1b[1;1H\x1b[2@", "ICH pushing a glyph off the right edge leaves no lone lead"},
        };
        for (const auto &t : cases) {
            Screen s{Extent{10, 2}};
            vt::Parser p;
            feed(s, p, t.in);
            whole(s, t.name);
        }
    }

    const std::string CSI = "\x1b[";

    // 1) A wide char lays down lead(width2)+spacer(width0).
    {
        Screen s{Extent{20, 3}}; vt::Parser p;
        feed(s, p, "\x1b[H漢");
        ck(at(s, 0, 0).width == 2, "wide lead width==2");
        ck(at(s, 0, 0).cp == U'漢', "wide lead cp");
        ck(at(s, 0, 1).width == 0, "wide spacer width==0");
    }

    // 2) Overwrite the LEAD with a narrow char -> spacer must be dissolved.
    {
        Screen s{Extent{20, 3}}; vt::Parser p;
        feed(s, p, "\x1b[H漢");
        feed(s, p, "\x1b[HX");                // narrow over the lead (col 0)
        ck(at(s, 0, 0).cp == U'X' && at(s, 0, 0).width == 1, "lead overwritten by X");
        ck(at(s, 0, 1).width != 0, "orphan spacer dissolved");  // must NOT be a spacer
        ck(at(s, 0, 1).blank(), "old spacer now blank");
    }

    // 3) Overwrite the SPACER with a narrow char -> lead must be dissolved.
    {
        Screen s{Extent{20, 3}}; vt::Parser p;
        feed(s, p, "\x1b[H漢");
        feed(s, p, "\x1b[1;2HY");             // narrow over the spacer (col 1)
        ck(at(s, 0, 1).cp == U'Y' && at(s, 0, 1).width == 1, "spacer overwritten by Y");
        ck(at(s, 0, 0).width != 2, "orphan lead dissolved");    // must NOT be a wide lead
        ck(at(s, 0, 0).blank(), "old lead now blank");
    }

    // 4) Overwrite a wide with another wide (shifted by one) -> no orphan.
    {
        Screen s{Extent{20, 3}}; vt::Parser p;
        feed(s, p, "\x1b[H漢字");             // cols 0-1 lead+sp, 2-3 lead+sp
        feed(s, p, "\x1b[1;2H日");            // wide starting at col 1 (over sp+lead)
        ck(at(s, 0, 0).blank(), "col0 lead dissolved when wide lands on its spacer");
        ck(at(s, 0, 1).cp == U'日' && at(s, 0, 1).width == 2, "new wide lead at col1");
        ck(at(s, 0, 2).width == 0, "new wide spacer at col2");
        ck(at(s, 0, 3).blank(), "col3 orphan (old 字 spacer) dissolved");
    }

    // 5) Wide char at the LAST column must wrap (never write out of bounds).
    {
        Screen s{Extent{4, 2}}; vt::Parser p;   // 4 cols
        feed(s, p, "\x1b[HAAA");                 // fill cols 0,1,2; cursor at col 3
        feed(s, p, "漢");                        // wide can't fit at col 3 -> wraps
        // On the wrapped line the wide char sits at col 0.
        ck(at(s, 1, 0).width == 2 && at(s, 1, 0).cp == U'漢', "wide wrapped to next line");
        ck(at(s, 1, 1).width == 0, "wrapped wide spacer");
    }

    // 6) Stream lots of wide + narrow mixed; every spacer has a lead to its left,
    //    every lead has a spacer to its right (no orphans anywhere).
    {
        Screen s{Extent{40, 5}}; vt::Parser p;
        feed(s, p, "\x1b[H漢aB字c日X本語Zz漢字\r\n");
        for (int r = 0; r < 5; ++r) {
            for (int c = 0; c < 40; ++c) {
                const Cell &cell = at(s, r, c);
                if (cell.width == 2) {
                    ck(c + 1 < 40 && at(s, r, c + 1).width == 0, "lead followed by spacer");
                }
                if (cell.width == 0) {
                    ck(c - 1 >= 0 && at(s, r, c - 1).width == 2, "spacer preceded by lead");
                }
            }
        }
    }

    std::printf(fails ? "%d WIDECHAR CHECK(S) FAILED\n" : "ALL WIDECHAR CHECKS PASS\n", fails);
    return fails ? 1 : 0;
}
