// SPDX-License-Identifier: MIT
//
// paint_test — the inverse of feed_output(), checked by toe itself.
//
// The contract (toe/term/paint.hpp): what paint_* writes, fed into a fresh
// Model of the same size, gives the same cells -- glyph, width, pen,
// combining marks, hyperlink target -- the same modes, and the cursor in
// the same place. Every case here is "feed A, paint A, feed B, compare",
// over hand-written screens and over random streams, so a paint bug and a
// parse bug can't hide behind each other.
//
// Also here: the relay helpers (toe/vt/sequence.hpp) and mouse encoding
// (toe/input/mouse.hpp), against the spellings xterm uses.

#include <cstdio>
#include <random>
#include <string>
#include <string_view>

#include "toe/input/mouse.hpp"
#include "toe/term/paint.hpp"
#include "toe/term/snapshot.hpp"
#include "toe/term/update.hpp"
#include "toe/vt/sequence.hpp"

using namespace toe;

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

std::string show(std::string_view s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == 0x1b) o += "\\e";
        else if (c < 0x20 || c == 0x7f) {
            char b[8];
            std::snprintf(b, sizeof b, "\\x%02x", c);
            o += b;
        } else o += static_cast<char>(c);
    }
    return o;
}

// The viewport of `a` and `b`, cell by cell, plus cursor and modes.
bool same_screen(const term::Model &a, const term::Model &b, const char *what) {
    const term::Screen &x = a.screen, &y = b.screen;
    for (int r = 0; r < x.size().rows; ++r) {
        const auto ra = x.row(Row{r}), rb = y.row(Row{r});
        for (std::size_t c = 0; c < ra.size(); ++c) {
            const term::Cell &p = ra[c], &q = rb[c];
            const bool ok = term::draws_same(x, p, y, q);
            if (!ok) {
                std::printf("FAIL %s: cell (%d,%zu) differs: U+%04X w%d vs U+%04X w%d%s%s\n", what, r, c,
                            static_cast<unsigned>(p.cp), p.width, static_cast<unsigned>(q.cp), q.width,
                            p.pen == q.pen ? "" : " (pen)", x.link_uri(p.link) == y.link_uri(q.link) ? "" : " (link)");
                ++failures;
                return false;
            }
        }
    }
    const auto modes = [](const term::Screen &s) {
        std::string m;
        term::paint_modes(m, s);
        return m;
    };
    if (modes(x) != modes(y)) {
        std::printf("FAIL %s: modes differ\n  %s\n  %s\n", what, show(modes(x)).c_str(), show(modes(y)).c_str());
        ++failures;
        return false;
    }
    if (x.cursor() != y.cursor()) {
        std::printf("FAIL %s: cursor (%d,%d) vs (%d,%d)\n", what, x.cursor().row.v, x.cursor().col.v, y.cursor().row.v,
                    y.cursor().col.v);
        ++failures;
        return false;
    }
    return true;
}

term::Model model(int cols, int rows) {
    term::Config cfg;
    return term::Model{cfg, Extent{cols, rows}};
}

// Feed `bytes`, paint the viewport + modes + cursor, feed that into a fresh
// model, compare.
void roundtrip(std::string_view bytes, const char *what, int cols = 40, int rows = 8) {
    term::Model a = model(cols, rows);
    (void)term::feed_output(a, bytes);
    std::string paint;
    term::paint_rows(paint, a.screen, 0, rows - 1);
    term::paint_modes(paint, a.screen);
    term::place_cursor(paint, a.screen);
    term::Model b = model(cols, rows);
    (void)term::feed_output(b, paint);
    same_screen(a, b, what);
}

void test_cells() {
    roundtrip("plain text", "plain text");
    roundtrip("\x1b[1;3;4mbold italic underlined\x1b[0m and not", "attributes");
    roundtrip("\x1b[2;5;7;8;9;53mfaint blink reverse hidden strike overline", "more attributes");
    roundtrip("\x1b[4:3mcurly\x1b[4:2m double\x1b[58;2;255;0;0m red line\x1b[58;5;99m indexed line", "underline styles + colour");
    roundtrip("\x1b[31mred \x1b[91mbright \x1b[38;5;200m256 \x1b[38;2;1;2;3mrgb \x1b[42m\x1b[48;5;17mbg", "colours");
    roundtrip("\x1b[44m  \x1b[0m trailing coloured blanks kept \x1b[44m   ", "coloured blanks");
    roundtrip("wide: 界界 and an emoji 👍 end", "wide glyphs");
    roundtrip("e\xcc\x81 combining, \xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd skin tone", "combining marks");
    roundtrip("\x1b]8;;https://example.com\x1b\\a link\x1b]8;;\x1b\\ then \x1b]8;;https://b.example\x1b\\another\x1b]8;;\x1b\\",
              "hyperlinks");
    roundtrip("\x1b[3;5Hplaced\x1b[6;1Hlower\x1b[2;20H", "cursor placement");
    // a wide glyph at the last column wraps, as the terminal would
    roundtrip(std::string(39, 'x') + "界", "wide glyph at the edge");
}

void test_modes() {
    roundtrip("\x1b[?25l\x1b[5 q\x1b[?2004h\x1b[?1h\x1b=", "cursor, paste, keys");
    roundtrip("\x1b[?1002h\x1b[?1006h\x1b[?1004h", "mouse button + sgr + focus");
    roundtrip("\x1b[?1003h\x1b[?1015h", "mouse any + urxvt");
    roundtrip("\x1b[?9h", "mouse x10");
    roundtrip("\x1b[>1u\x1b[>4;2m", "kitty flags + modifyOtherKeys");
    roundtrip("\x1b[?1000h\x1b[?1000l\x1b[2 q", "modes turned back off");
}

// History: lines streamed through paint_lines land the same way, soft wraps
// kept (so the terminal can reflow them).
void test_lines() {
    term::Model a = model(20, 4);
    std::string in;
    for (int i = 0; i < 12; ++i) in += "line " + std::to_string(i) + (i == 5 ? std::string(30, '#') : "") + "\r\n";
    in += "\x1b[32mlast";
    (void)term::feed_output(a, in);
    const term::Screen &s = a.screen;
    std::string paint;
    term::paint_lines(paint, s, 0, s.viewport_to_abs(0) + s.size().rows);
    term::Model b = model(20, 4);
    (void)term::feed_output(b, paint);
    // the screens' text agrees row for row, history too
    const term::Screen &t = b.screen;
    bool ok = s.viewport_to_abs(0) == t.viewport_to_abs(0);
    for (std::int64_t r = 0; ok && r < s.viewport_to_abs(0) + s.size().rows; ++r) {
        const auto x = s.abs_row_cells(r), y = t.abs_row_cells(r);
        for (std::size_t c = 0; ok && c < x.size(); ++c) ok = x[c].cp == y[c].cp && x[c].pen == y[c].pen;
        ok = ok && s.wrapped_abs(r) == t.wrapped_abs(r);
    }
    check(ok, "paint_lines: history and screen land as they were, soft wraps kept");
}

// Panes: paint_rows at an offset and a width never touches outside them.
void test_pane() {
    term::Model a = model(10, 3);
    (void)term::feed_output(a, "pane");
    term::Model big = model(30, 5);
    (void)term::feed_output(big, std::string(150, '.'));  // a full screen of dots
    std::string paint;
    term::paint_rows(paint, a.screen, 0, 2, 1, 5);
    (void)term::feed_output(big, paint);
    const auto row1 = big.screen.row(Row{1});
    bool ok = row1[4].cp == U'.' && row1[5].cp == U'p' && row1[9].cp == U' ' && row1[14].cp == U' ' && row1[15].cp == U'.';
    check(ok, "paint_rows at an offset: the pane is drawn, its neighbours untouched");
}

// Random streams: whatever a program writes, the painted screen reads back
// the same. Deterministic seeds so a failure reproduces.
void test_random() {
    static constexpr std::string_view pieces[] = {
        "a",       "word ",       "界",          "e\xcc\x81",    "\r\n",        "\x1b[1m",       "\x1b[0m",
        "\x1b[31m", "\x1b[38;5;123m", "\x1b[48;2;9;8;7m", "\x1b[4:3m", "\x1b[7m", "\x1b[H", "\x1b[3;7H",
        "\x1b[K",  "\x1b[2J",     "\x1b[A",       "\x1b[5C",      "\t",          "\x1b]8;;u1\x1b\\", "\x1b]8;;\x1b\\",
        "\x1b[?25l", "\x1b[?25h", "\x1b[?1000h",  "\x1b[?1006h",  "\x1b[?2004h", "\x1b[>3u",       "\x1b[<u",
        "\x1b[2 q", "👍",        "\x1b[L",       "\x1b[2M",      "\x1b[3@",     "\x1b[P",
    };
    for (unsigned seed = 1; seed <= 200; ++seed) {
        std::mt19937 rng{seed};
        std::string in;
        for (int i = 0; i < 300; ++i) in += pieces[rng() % std::size(pieces)];
        char what[40];
        std::snprintf(what, sizeof what, "random stream, seed %u", seed);
        const int before = failures;
        roundtrip(in, what, 23, 7);
        if (failures != before) {
            std::printf("  input: %s\n", show(in).c_str());
            return;
        }
    }
}

// ── drawing between a program's bytes ───────────────────────────────────────
// A host draws its own UI between a program's output: neutral_state, its
// drawing, paint_cursor_state. The program's next bytes must land exactly
// as if nothing had happened -- checked by sending the same tail with and
// without an interruption and comparing the screens.
void interrupted(std::string_view head, std::string_view tail, const char *what) {
    term::Model clean = model(20, 6), real = model(20, 6);
    (void)term::feed_output(clean, head);
    (void)term::feed_output(clean, tail);
    // the real terminal: the program's head, then the host's drawing, then the tail
    term::Model mirror = model(20, 6);
    (void)term::feed_output(mirror, head);
    std::string between;
    term::neutral_state(between, mirror.screen);
    between += "\x1b[6;1H\x1b[44mHOST UI\x1b[0m";  // the host draws on the last row...
    term::paint_rows(between, mirror.screen, 5, 5);  // ...and puts back what was under it
    term::paint_cursor_state(between, mirror.screen);
    (void)term::feed_output(real, head);
    (void)term::feed_output(real, between);
    (void)term::feed_output(real, tail);
    same_screen(clean, real, what);
}

void test_interruptions() {
    interrupted("hello", " world", "plain text continues");
    interrupted("\x1b[1;31mred", " still red", "the pen survives");
    interrupted(std::string(20, 'x'), "y", "a pending wrap survives");
    interrupted(std::string(18, 'x') + "界", "y", "a pending wrap after a wide glyph survives");
    interrupted("\x1b[2;4r\x1b[?6h\x1b[2;3Hin region", " more\n\nscroll", "origin mode and region survive");
    interrupted("\x1b[?69h\x1b[3;10s\x1b[2;5Hmargins", " text that wraps at the margin", "left/right margins survive");
    interrupted("\x1b[4habc\x1b[1G", "Z", "insert mode survives");
    interrupted("\x1b(0lqk", "x", "DEC graphics in G0 survives");
    interrupted("\x1b)0\x0elq", "k\x0fA", "G1 shifted in survives");
    interrupted("\x1b]8;;https://x\x1b\\li", "nk\x1b]8;;\x1b\\", "an open hyperlink survives");
    interrupted("\x1b[?25lhidden", "!", "a hidden cursor stays hidden");
}

// ── THP's `vt` snapshot (toe/term/snapshot.hpp) ─────────────────────────────
// Feed A, snapshot A, feed the snapshot into a fresh B of the same size:
// screen, modes, cursor, title, and every history row (text, pen, soft wrap)
// must agree -- and so must what the program's NEXT bytes do to each.

bool same_history(const term::Model &a, const term::Model &b, const char *what) {
    const term::Screen &s = a.screen, &t = b.screen;
    const std::int64_t na = s.viewport_to_abs(0) + s.scroll_offset(), nb = t.viewport_to_abs(0) + t.scroll_offset();
    if (na != nb) {
        std::printf("FAIL %s: %lld history rows vs %lld\n", what, static_cast<long long>(na), static_cast<long long>(nb));
        ++failures;
        return false;
    }
    for (std::int64_t r = 0; r < na; ++r) {
        const auto x = s.abs_row_cells(r), y = t.abs_row_cells(r);
        bool ok = s.wrapped_abs(r) == t.wrapped_abs(r);
        for (std::size_t c = 0; ok && c < x.size() && c < y.size(); ++c) ok = term::draws_same(s, x[c], t, y[c]);
        if (!ok) {
            std::printf("FAIL %s: history row %lld differs\n", what, static_cast<long long>(r));
            ++failures;
            return false;
        }
    }
    return true;
}

/// Snapshot `in` at cols x rows; the copy must match, now and after `next`.
void snapshot_case(std::string_view in, std::string_view next, const char *what, int cols = 30, int rows = 6) {
    term::Model a = model(cols, rows);
    (void)term::feed_output(a, in);
    const std::string snap = term::vt_snapshot(a);
    term::Model b = model(cols, rows);
    (void)term::feed_output(b, snap);
    const int before = failures;
    if (same_screen(a, b, what) && same_history(a, b, what)) {
        if (a.screen.window_title() != b.screen.window_title() || a.screen.on_alt_screen() != b.screen.on_alt_screen()) {
            std::printf("FAIL %s: title / screen differ ('%s' vs '%s')\n", what, a.screen.window_title().c_str(),
                        b.screen.window_title().c_str());
            ++failures;
        }
        // the program carries on: both must take its next bytes the same way
        (void)term::feed_output(a, next);
        (void)term::feed_output(b, next);
        std::string after = std::string{what} + ", then the program's next bytes";
        if (same_screen(a, b, after.c_str())) (void)same_history(a, b, after.c_str());
    }
    if (failures != before) std::printf("  input: %s\n  snapshot: %s\n", show(in).c_str(), show(snap).c_str());
}

void test_snapshot() {
    std::string hist;
    for (int i = 0; i < 40; ++i)
        hist += "\x1b[3" + std::to_string(i % 8) + "mline " + std::to_string(i) + (i % 7 == 0 ? std::string(45, '~') : "") + "\x1b[0m\r\n";
    snapshot_case("just a prompt $ ", "ls\r\n", "a fresh shell");
    snapshot_case(hist + "$ ", "more\r\nand more\r\n", "history with colours and soft wraps");
    snapshot_case(hist + "\x1b]2;my title\x07\x1b]1;icon\x07$ ", "x", "the window and icon titles");
    snapshot_case("\x1b[2;5r\x1b[3;1Hregion", "\n\n\n\n\nscrolled in the region", "a scroll region");
    snapshot_case("\x1b[?6h\x1b[2;4r\x1b[2;3Hin", " origin\n\nmore", "origin mode within the region");
    snapshot_case("\x1b[?7l" + std::string(40, 'n'), "END", "autowrap off");
    snapshot_case(std::string(30, 'w'), "rap", "a pending wrap at the last column");
    snapshot_case("\x1b[?5h\x1b[?2004h\x1b[?1002h\x1b[?1006h\x1b[5 q", "", "reverse video, paste, mouse, cursor shape");
    snapshot_case("\x1b[1;4;38;2;10;20;30mpen open", " still the pen", "the pen carries on");
    snapshot_case("\x1b]8;;https://example.com\x1b\\lin", "k\x1b]8;;\x1b\\ after", "an open hyperlink carries on");
    // the alternate screen, with the primary (and its history) under it
    snapshot_case(hist + "$ vim\r\n\x1b[?1049h\x1b[H\x1b[2Jvim's own screen\x1b[4;2Hcursor", "\x1b[?1049lback at the prompt",
                  "vim on the alternate screen, the shell under it");
    snapshot_case("$ less\x1b[?1049h\x1b[?1h\x1b=\x1b[Hpage 1", "\x1b[?1049l\x1b[?1l\x1b>$ ", "less, keys in application mode");
    // the screen alone (a host skipping a slow link ahead): the same screen, the
    // cursor, the title -- and of the history, the newest rows asked for
    for (const std::size_t keep : {std::size_t{0}, std::size_t{5}}) {
        term::Model a = model(30, 6);
        (void)term::feed_output(a, hist + "\x1b]2;thin\x07$ here");
        term::Model b = model(30, 6);
        (void)term::feed_output(b, term::vt_snapshot(a, keep));
        const std::string what = "the screen and " + std::to_string(keep) + " rows above it";
        const auto row = [](const term::Model &m, std::int64_t abs) {
            std::string s;
            for (const auto &c : m.screen.abs_row_cells(abs)) s.push_back(c.cp > 0 && c.cp < 0x80 ? static_cast<char>(c.cp) : ' ');
            return s;
        };
        bool rows_same = b.screen.history_rows() == static_cast<std::int32_t>(keep);
        for (std::int64_t r = 0; r < static_cast<std::int64_t>(keep) + 6 && rows_same; ++r)
            rows_same = row(b, r) == row(a, a.screen.history_rows() - static_cast<std::int64_t>(keep) + r);
        if (!same_screen(a, b, what.c_str()) || !rows_same || a.screen.window_title() != b.screen.window_title()) {
            std::printf("FAIL %s: %d rows of history, rows the same %d, title '%s'\n", what.c_str(), b.screen.history_rows(), rows_same ? 1 : 0,
                        b.screen.window_title().c_str());
            ++failures;
        }
        (void)term::feed_output(a, "\r\nnext\r\nlines");
        (void)term::feed_output(b, "\r\nnext\r\nlines");
        (void)same_screen(a, b, (what + ", then the program's next bytes").c_str());
    }
    // random streams, as test_random
    static constexpr std::string_view pieces[] = {
        "a",        "word ",        "界",              "e\xcc\x81",  "\r\n",       "\r\n",          "\x1b[1m",
        "\x1b[0m",  "\x1b[31m",     "\x1b[48;2;9;8;7m", "\x1b[4:3m",  "\x1b[H",     "\x1b[3;7H",     "\x1b[K",
        "\x1b[A",   "\x1b[5C",      "\t",              "👍",         "\x1b[L",     "\x1b[2M",       "\x1b[?25l",
        "\x1b[?25h", "\x1b]2;t\x07", "\x1b[2;5r",       "\x1b[r",     "\x1b[?1049h", "\x1b[?1049l",
    };
    for (unsigned seed = 1; seed <= 150; ++seed) {
        std::mt19937 rng{seed};
        std::string in;
        for (int i = 0; i < 400; ++i) in += pieces[rng() % std::size(pieces)];
        char what[48];
        std::snprintf(what, sizeof what, "vt snapshot, random stream %u", seed);
        const int before = failures;
        snapshot_case(in, "tail\r\nend", what, 23, 7);
        if (failures != before) return;
    }
}

// ── relay helpers ─────────────────────────────────────────────────────────────────────────

void test_sequence() {
    using vt::sequence_length;
    check(sequence_length("\x1b[1;2H...") == 6, "CSI ends at its final byte");
    check(sequence_length("\x1b[1;2") == 0, "an unfinished CSI is incomplete");
    check(sequence_length("\x1b]0;title\a.") == 10, "OSC ends at BEL");
    check(sequence_length("\x1b]0;title\x1b\\") == 11, "OSC ends at ST");
    check(sequence_length("\x1b]0;title\x1b") == 0, "OSC whose ST hasn't arrived is incomplete");
    check(sequence_length("\x1bP$qm\x1b\\") == 7, "DCS ends at ST");
    check(sequence_length("\x1b(B") == 3, "ESC ( B");
    check(sequence_length("\x1b\x1b[A") == 1, "ESC ESC: the first was abandoned");
    check(sequence_length("\x1b" "7") == 2, "ESC 7");
    check(sequence_length("\x1b[1\n") == 3, "a control byte ends a malformed CSI");
    // a stream split anywhere is cut at the same places
    const std::string_view s = "\x1b[38;2;1;2;3m\x1b]8;;x\x1b\\";
    for (std::size_t k = 1; k < 13; ++k) check(sequence_length(s.substr(0, k)) == 0, "every prefix of a CSI is incomplete");
    check(vt::incomplete_utf8_tail("ab\xe7\x95") == 2, "two bytes of a three-byte character held");
    check(vt::incomplete_utf8_tail("ab\xe7\x95\x8c") == 0, "a whole character isn't held");

    const auto c = vt::split_csi("\x1b[?1049;2004h");
    check(c.marker == '?' && c.params == "1049;2004" && c.final == 'h' && c.intermediates.empty(), "split a private CSI");
    check(vt::param(c.params, 1) == 2004 && vt::param(c.params, 2, -1) == -1, "params by index, default when absent");
    check(vt::param("4:3;5", 0) == 4, "a sub-parameter list reads as its first");
    check(vt::split_csi("\x1b[2 q").intermediates == " ", "intermediates");

    check(vt::is_query("\x1b[c") && vt::is_query("\x1b[>c") && vt::is_query("\x1b[6n") && vt::is_query("\x1b[?2004$p") &&
              vt::is_query("\x1b[>q") && vt::is_query("\x1b[?u") && vt::is_query("\x1b[18t") && vt::is_query("\x1bP$qm\x1b\\") &&
              vt::is_query("\x1b]11;?\a") && vt::is_query("\x1b]52;c;?\x1b\\"),
          "queries are queries");
    check(!vt::is_query("\x1b[1m") && !vt::is_query("\x1b[>4;2m") && !vt::is_query("\x1b[>1u") && !vt::is_query("\x1b[8;24;80t") &&
              !vt::is_query("\x1b]11;#000000\a") && !vt::is_query("\x1b]0;title?\a") && !vt::is_query("\x1b[?1049h") &&
              !vt::is_query("\x1b[22;0t"),
          "settings are not queries");
    check(!vt::is_query("\x1b[8;24;80t") && !vt::is_query("\x1b[2t"), "window changes (resize, iconify) are not queries");
}

std::string mouse(MouseReport r, MouseTracking t, MouseEncoding e) {
    MouseBuf buf;
    const auto s = encode_mouse(r, MouseContext{t, e}, buf);
    return std::string(s.data(), s.size());
}

void test_mouse() {
    using T = MouseTracking;
    using E = MouseEncoding;
    check(mouse({0, 10, 5, false}, T::normal, E::sgr) == "\x1b[<0;10;5M", "SGR press");
    check(mouse({0, 10, 5, true}, T::normal, E::sgr) == "\x1b[<0;10;5m", "SGR release");
    check(mouse({0, 10, 5, false}, T::normal, E::legacy) == "\x1b[M *%", "legacy press");
    check(mouse({0, 10, 5, true}, T::normal, E::legacy) == "\x1b[M#*%", "legacy release is button 3");
    check(mouse({64, 1, 1, false}, T::normal, E::legacy) == "\x1b[M`!!", "legacy wheel");
    check(mouse({0, 10, 5, true}, T::normal, E::urxvt) == "\x1b[35;10;5M", "urxvt release");
    check(mouse({0, 300, 5, false}, T::normal, E::legacy).empty(), "legacy can't say column 300: nothing");
    check(mouse({0, 300, 5, false}, T::normal, E::utf8) == "\x1b[M \xc5\x8c%", "UTF-8 mode can");
    check(mouse({32, 3, 3, false}, T::normal, E::sgr).empty(), "normal mode: no motion");
    check(mouse({32, 3, 3, false}, T::button, E::sgr) == "\x1b[<32;3;3M", "button mode: drag");
    check(mouse({35, 3, 3, false}, T::button, E::sgr).empty(), "button mode: no bare motion");
    check(mouse({35, 3, 3, false}, T::any, E::sgr) == "\x1b[<35;3;3M", "any mode: bare motion");
    check(mouse({4 + 0, 3, 3, false}, T::x10, E::legacy) == "\x1b[M ##", "X10: no modifiers");
    check(mouse({0, 3, 3, true}, T::x10, E::legacy).empty(), "X10: no releases");
    check(mouse({0, 3, 3, false}, T::off, E::sgr).empty(), "off: nothing");

    // the Screen says what the program asked for
    term::Model m = model(10, 3);
    (void)term::feed_output(m, "\x1b[?1002h\x1b[?1006h");
    const MouseContext ctx = m.screen.mouse_context();
    check(ctx.tracking == T::button && ctx.encoding == E::sgr, "mouse_context follows DECSET");
}

}  // namespace

int main() {
    test_cells();
    test_modes();
    test_lines();
    test_pane();
    test_random();
    test_interruptions();
    test_snapshot();
    test_sequence();
    test_mouse();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("paint: every screen painted reads back the same; vt snapshots exact; sequence + mouse encoding ok\n");
    return 0;
}
