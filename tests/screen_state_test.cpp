// SPDX-License-Identifier: MIT
//
// State that must stay consistent when features meet: margins and origin
// mode, the pending wrap, DEC line attributes and the two screen buffers,
// marks through history and resizes, and the bounds every size computed
// from the grid relies on.
//
// Each rule is cited from where it is defined: DEC STD 070, the VT510
// manual, and xterm's source (CursorSet, InsertLine, ClearBufRows,
// repaint_line, set_left_right_margin_mode), which esctest2 checks against.

#include "toe/term/rowring.hpp"
#include "toe/term/update.hpp"

#include <cstdio>
#include <new>
#include <string>
#include <string_view>

using namespace toe;
using LineAttr = term::Screen::LineAttr;

static int failures = 0;

static void expect(bool cond, const char *what) {
    std::printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond) ++failures;
}

struct T {
    term::Config cfg;
    term::Model m;
    explicit T(std::int32_t cols = 10, std::int32_t rows = 6) : m{cfg, Extent{cols, rows}} {}
    T &operator<<(std::string_view bytes) {
        (void)term::feed_output(m, bytes);
        return *this;
    }
    [[nodiscard]] const term::Screen &s() const { return m.screen; }
    [[nodiscard]] char32_t at(std::int32_t r, std::int32_t c) const {
        return m.screen.row(Row{r})[static_cast<std::size_t>(c)].cp;
    }
    [[nodiscard]] std::int32_t row() const { return m.screen.cursor().row.get(); }
    [[nodiscard]] std::int32_t col() const { return m.screen.cursor().col.get(); }
    [[nodiscard]] LineAttr attr(std::int32_t r) const { return m.screen.line_attr(r); }
};

static void margins_and_origin() {
    // DECSTBM homes the cursor to the HOME POSITION: with DECOM set that is
    // the region's top-left (xterm CursorSet(0, 0, flags); DEC STD 070).
    {
        T t;
        t << "\x1b[?6h\x1b[3;5r";
        expect(t.row() == 2 && t.col() == 0, "DECSTBM under DECOM homes to the region's top");
    }
    {
        T t;
        t << "\x1b[4;4H\x1b[3;5r";
        expect(t.row() == 0 && t.col() == 0, "DECSTBM without DECOM homes to the page");
    }
    {   // a bottom past the screen is the screen's bottom (xterm), not refused
        T t;
        t << "\x1b[?6h\x1b[2;99r\x1b[99;1H";
        expect(t.row() == 5, "DECSTBM: a bottom past the screen is its last line");
        t << "\x1b[1;1H";
        expect(t.row() == 1, "DECSTBM: ...and the top is the one asked for");
    }
    {   // a refused region changes nothing, the cursor included
        T t;
        t << "\x1b[3;4H\x1b[5;2r";
        expect(t.row() == 2 && t.col() == 3, "DECSTBM refused (top >= bottom): the cursor stays");
    }
    {   // DECSTBM cancels a pending wrap: the next glyph lands at home, not
        // at the start of the line below it
        T t;
        t << "0123456789";   // row 0 full, wrap pending
        t << "\x1b[2;5rX";
        expect(t.at(0, 0) == U'X' && t.at(1, 0) == U' ', "DECSTBM cancels a pending wrap");
    }
    // DECSLRM likewise: home is the margins' corner under DECOM (xterm
    // CASE_ANSI_SC -> CursorSet(0, 0, flags)).
    {
        T t;
        t << "\x1b[?69h\x1b[?6h\x1b[2;5r\x1b[3;6s";
        expect(t.row() == 1 && t.col() == 2, "DECSLRM under DECOM homes to the margins' corner");
    }
    {
        T t;
        t << "\x1b[?69h\x1b[4;4H\x1b[3;6s";
        expect(t.row() == 0 && t.col() == 0, "DECSLRM without DECOM homes to the page");
    }
    {
        T t;
        t << "\x1b[?69h\x1b[?6h\x1b[3;99s\x1b[1;99H";
        expect(t.col() == 9, "DECSLRM: a right margin past the screen is its last column");
    }
}

static void pending_wrap() {
    // IL and DL reset the pending wrap (xterm InsertLine / DeleteLine call
    // ResetWrap): after them the cursor is at the left margin, and the next
    // glyph goes THERE, not to the start of the following line.
    {
        T t;
        t << "0123456789\x1b[LX";
        expect(t.at(0, 0) == U'X' && t.row() == 0, "IL cancels a pending wrap");
    }
    {
        T t;
        t << "0123456789\x1b[MX";
        expect(t.at(0, 0) == U'X' && t.row() == 0, "DL cancels a pending wrap");
    }
}

static void line_attributes() {
    // Each buffer has its own line attributes, as it has its own cells: the
    // reviewer's sequence. Primary row 5 double width; the alternate screen
    // makes its row 5 single; back on the primary, row 5 is double still.
    {
        T t;
        t << "\x1b[6;1H\x1b#6";
        expect(t.attr(5) == LineAttr::double_width, "DECDWL marks the row");
        t << "\x1b[?1049h";
        expect(t.attr(5) == LineAttr::normal, "the alternate screen starts single width");
        t << "\x1b[6;1H\x1b#3";
        expect(t.attr(5) == LineAttr::double_top, "the alternate screen's own attribute");
        t << "\x1b[6;1H\x1b#5";
        t << "\x1b[?1049l";
        expect(t.attr(5) == LineAttr::double_width, "the primary keeps ITS attribute through 1049");
        t << "\x1b[?1049h";
        expect(t.attr(5) == LineAttr::normal, "1049 clears the alternate screen's attributes too");
    }
    {   // 47 doesn't clear the alternate buffer: its attributes persist with it
        T t;
        t << "\x1b[?47h\x1b[2;1H\x1b#6\x1b[?47l";
        expect(t.attr(1) == LineAttr::normal, "leaving 47: the primary's row is its own");
        t << "\x1b[?47h";
        expect(t.attr(1) == LineAttr::double_width, "back on 47: the alternate row kept its attribute");
    }
    // An attribute belongs to its LINE: it moves with it (xterm LineData).
    {   // full-screen scroll
        T t;
        t << "\x1b[6;1H\x1b#6\n";
        expect(t.attr(4) == LineAttr::double_width && t.attr(5) == LineAttr::normal,
               "a scroll moves the attribute up with its line; the new line is single");
    }
    {   // a region scroll (rows 2..5), the region's own rotation
        T t;
        t << "\x1b[4;1H\x1b#6\x1b[2;5r\x1b[5;1H\n";
        expect(t.attr(2) == LineAttr::double_width && t.attr(3) == LineAttr::normal,
               "a region scroll moves the attribute with its line");
    }
    {   // RI at the top of a region scrolls down
        T t;
        t << "\x1b[3;1H\x1b#6\x1b[2;5r\x1b[2;1H\x1bM";
        expect(t.attr(3) == LineAttr::double_width && t.attr(2) == LineAttr::normal &&
                   t.attr(1) == LineAttr::normal,
               "RI moves the attribute down with its line");
    }
    {   // IL / DL
        T t;
        t << "\x1b[3;1H\x1b#6\x1b[2;1H\x1b[2L";
        expect(t.attr(4) == LineAttr::double_width && t.attr(2) == LineAttr::normal, "IL moves the attribute down");
        t << "\x1b[1;1H\x1b[3M";
        expect(t.attr(1) == LineAttr::double_width && t.attr(4) == LineAttr::normal, "DL moves it up");
    }
    {   // a top-anchored region keeps the rows below it (a status line)
        T t;
        t << "\x1b[6;1H\x1b#6\x1b[1;4r\x1b[4;1H\n";
        expect(t.attr(5) == LineAttr::double_width, "the status line under a top-anchored region keeps its attribute");
    }
    {   // erasing whole lines makes them single width (xterm ClearBufRows)
        T t;
        t << "\x1b[2;1H\x1b#6\x1b[5;1H\x1b#6\x1b[3;1H\x1b[J";
        expect(t.attr(1) == LineAttr::double_width && t.attr(4) == LineAttr::normal, "ED 0: lines below erased are single");
        t << "\x1b[1J";
        expect(t.attr(1) == LineAttr::normal, "ED 1: lines above erased are single");
        t << "\x1b[4;1H\x1b#6\x1b[2J";
        expect(t.attr(3) == LineAttr::normal, "ED 2: every line single");
    }
    {   // DECLRMM and double-size lines exclude each other (DEC STD 070)
        T t;
        t << "\x1b[2;1H\x1b#6\x1b[?69h";
        expect(t.attr(1) == LineAttr::normal, "setting DECLRMM makes every line single width");
        t << "\x1b#6";
        expect(t.attr(1) == LineAttr::normal, "DECDWL is ignored under DECLRMM");
    }
    {   // DECALN and RIS reset them; DECCOLM too (xterm set_column_mode)
        T t;
        t << "\x1b[2;1H\x1b#6\x1b#8";
        expect(t.attr(1) == LineAttr::normal, "DECALN: single width");
        t << "\x1b[2;1H\x1b#6\x1b" "c";
        expect(t.attr(1) == LineAttr::normal, "RIS: single width");
    }
    {   // a line made double keeps the cursor near its visible half (xterm
        // repaint_line: at most cols / 2), and CUF stops at its last column
        // (LineMaxCol: (cols - 1) / 2)
        T t;
        t << "\x1b[1;9H\x1b#6";
        expect(t.col() == 5, "DECDWL moves the cursor to half the width");
        t << "\x1b[99C";
        expect(t.col() == 4, "CUF stops at the double line's last column");
        t << "\x1b[1;1H0123456789";
        expect(t.at(0, 4) == U'4' && t.at(1, 0) == U'5', "text on a double line wraps at its half");
    }
    {   // the cursor's line is the GRID's, whatever part of history is shown
        T t;
        for (int i = 0; i < 20; ++i) t << "x\r\n";
        t << "\x1b#6";
        t.m.screen.scroll(3);   // the user reads history
        t << "\x1b[1G\x1b[99C";
        expect(t.col() == 4, "a double line bounds CUF while the view is scrolled back");
    }
    {   // the alternate screen's crop keeps each row's attribute
        T t{10, 6};
        t << "\x1b[?1049h\x1b[2;1H\x1b#6";
        t.m.screen.resize(Extent{12, 6});
        expect(t.attr(1) == LineAttr::double_width, "an alternate-screen resize keeps the row's attribute");
    }
}

static void marks_through_history() {
    // A cluster's marks survive its line scrolling into history, the history
    // spilling into the line log, and a resize re-laying the screen.
    T t{20, 4};
    for (int i = 0; i < 3000; ++i) t << "e\u0301\u0302 \U0001F44D\U0001F3FD z\r\n";
    t.m.screen.resize(Extent{17, 4});
    t.m.screen.resize(Extent{23, 5});
    bool ok = true;
    const std::int64_t hist = t.s().history_rows();
    for (std::int64_t r = std::max<std::int64_t>(0, hist - 2500); r < hist; ++r) {
        const auto cells = t.s().abs_row_cells(r);
        if (cells.size() < 4) { ok = false; break; }
        const auto m0 = t.s().marks_of(cells[0]);
        const auto m2 = t.s().marks_of(cells[2]);
        if (cells[0].cp != U'e' || m0 != std::u32string_view{U"\u0301\u0302"} || cells[2].cp != U'\U0001F44D' ||
            m2 != std::u32string_view{U"\U0001F3FD"} || cells[2].width != 2) {
            ok = false;
            std::printf("       row %lld lost its clusters\n", static_cast<long long>(r));
            break;
        }
    }
    expect(ok && hist > 2000, "marks survive scrolling, spilling to the log, and resizes");
}

static void bounds() {
    static_assert(term::Screen::fit_size(Extent{1'000'000, 5}).cols == term::Screen::kMaxCols);
    static_assert(term::Screen::fit_size(Extent{80, 1'000'000}).rows == term::Screen::kMaxRows);
    static_assert(term::Screen::fit_size(Extent{-5, -5}).cols == term::Screen::kMinCols);
    {
        T t;
        t.m.screen.set_max_history(~std::size_t{0});
        expect(t.s().max_history() == term::Screen::kMaxHistory, "the scrollback cap is bounded");
    }
    {   // a size that doesn't fit is an allocation failure, never a wrap
        term::RowRing r;
        r.reset(4, 4, 0, term::Cell{});
        bool threw = false;
        try {
            r.reset(1 << 30, 1 << 30, ~std::size_t{0} / 2, term::Cell{});
        } catch (const std::bad_alloc &) {
            threw = true;
        }
        expect(threw, "RowRing: an impossible size throws");
        expect(r.rows() == 4 && r.cols() == 4, "RowRing: ...and the ring is as it was");
    }
}

int main() {
    margins_and_origin();
    pending_wrap();
    line_attributes();
    marks_through_history();
    bounds();
    if (failures) std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
