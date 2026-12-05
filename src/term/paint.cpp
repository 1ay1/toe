// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Painting a Screen back into bytes: see toe/term/paint.hpp.

#include "toe/term/paint.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>

namespace toe::term {

namespace {

void num(std::string &out, long v) {
    char buf[24];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    out.append(buf, r.ptr);
}

// SGR for a colour: `base` 30 (fg) / 40 (bg), 0 for none; `ext` 38 / 48 / 58.
void color(std::string &out, const Color &c, int base, int ext) {
    if (const auto ix = c.as<IndexedColor>()) {
        out.push_back(';');
        if (base && ix->index < 8) {
            num(out, base + ix->index);
        } else if (base && ix->index < 16) {
            num(out, base + 60 + (ix->index - 8));
        } else {
            num(out, ext);
            out += ";5;";
            num(out, ix->index);
        }
    } else if (const auto tc = c.as<TrueColor>()) {
        out.push_back(';');
        num(out, ext);
        out += ";2;";
        num(out, tc->rgb.r);
        out.push_back(';');
        num(out, tc->rgb.g);
        out.push_back(';');
        num(out, tc->rgb.b);
    }
}

void open_link(std::string &out, std::string_view uri) {
    out += "\x1b]8;;";
    out += uri;
    out += "\x1b\\";
}

}  // namespace

void append_utf8(std::string &out, char32_t ch) {
    const auto cp = static_cast<std::uint32_t>(ch);
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

void sgr(std::string &out, const Pen &p) {
    out += "\x1b[0";
    const Attr a = p.attr;
    if (has(a, Attr::Bold)) out += ";1";
    if (has(a, Attr::Faint)) out += ";2";
    if (has(a, Attr::Italic)) out += ";3";
    if (has(a, Attr::Underline)) {
        const auto u = static_cast<int>(p.underline);
        if (u <= 1) {
            out += ";4";
        } else {
            out += ";4:";
            num(out, u);
        }
    }
    if (has(a, Attr::Blink)) out += ";5";
    if (has(a, Attr::Reverse)) out += ";7";
    if (has(a, Attr::Hidden)) out += ";8";
    if (has(a, Attr::Strike)) out += ";9";
    if (has(a, Attr::Overline)) out += ";53";
    color(out, p.fg, 30, 38);
    color(out, p.bg, 40, 48);
    color(out, p.underline_color, 0, 58);
    out.push_back('m');
}

bool trimmable(const Cell &c) noexcept {
    return c.cp == U' ' && c.marks == 0 && c.link == 0 && c.pen.bg.index() == 0 &&
           !has(c.pen.attr, Attr::Reverse | Attr::Underline | Attr::Strike | Attr::Overline);
}

bool draws_same(const Screen &sa, const Cell &a, const Screen &sb, const Cell &b) noexcept {
    if (a.width != b.width) return false;
    if (trimmable(a) && trimmable(b)) return true;  // both blank, as drawn
    return a.cp == b.cp && a.pen == b.pen && sa.marks_of(a) == sb.marks_of(b) && sa.link_uri(a.link) == sb.link_uri(b.link);
}

int Painter::row(std::span<const Cell> cells, int width, Trim trim) {
    std::size_t end = std::min(cells.size(), static_cast<std::size_t>(std::max(width, 0)));
    if (trim == Trim::trailing)
        while (end > 0 && (trimmable(cells[end - 1]) || cells[end - 1].spacer())) --end;
    int col = 0;
    for (std::size_t i = 0; i < end; ++i) {
        const Cell &c = cells[i];
        if (c.spacer()) continue;  // printed with its wide glyph
        const int w = c.width == 2 ? 2 : 1;
        if (col + w > width) break;  // a wide glyph that wouldn't fit
        if (c.link != link_) {
            const std::string_view uri = s_.link_uri(c.link);
            if (link_ != 0) out_ += "\x1b]8;;\x1b\\";
            if (!uri.empty()) open_link(out_, uri);
            link_ = uri.empty() ? 0 : c.link;
        }
        if (!(c.pen == pen_)) {
            sgr(out_, c.pen);
            pen_ = c.pen;
        }
        // a control character in a cell can't be printed as itself: a blank
        append_utf8(out_, c.cp < 0x20 || c.cp == 0x7f ? U' ' : c.cp);
        for (const char32_t mk : s_.marks_of(c)) append_utf8(out_, mk);
        col += w;
    }
    return col;
}

void Painter::plain() {
    if (link_ != 0) {
        out_ += "\x1b]8;;\x1b\\";
        link_ = 0;
    }
    if (!pen_.is_default()) {
        out_ += "\x1b[0m";
        pen_ = Pen{};
    }
}

void move_to(std::string &out, int row, int col) {
    out += "\x1b[";
    num(out, row + 1);
    out.push_back(';');
    num(out, col + 1);
    out.push_back('H');
}

void paint_rows(std::string &out, const Screen &s, int first, int last, int top, int left, int width) {
    if (width < 0) width = s.size().cols;
    if (width <= 0) return;
    Painter p{out, s};
    for (int r = std::max(first, 0); r <= last; ++r) {
        move_to(out, top + r, left);
        const int printed = r < s.size().rows ? p.row(s.row(Row{r}), width) : 0;
        p.plain();
        if (printed < width) {  // the rest of the row, and nothing past it
            out += "\x1b[";
            num(out, width - printed);
            out += 'X';
        }
    }
    p.plain();
}

void paint_lines(std::string &out, const Screen &s, std::int64_t first, std::int64_t last) {
    const int cols = s.size().cols;
    Painter p{out, s};
    for (std::int64_t abs = std::max<std::int64_t>(first, 0); abs < last; ++abs) {
        // a soft-wrapped row is written whole, so the next one continues it
        const bool wrapped = abs + 1 < last && s.wrapped_abs(abs);
        const int printed = p.row(s.abs_row_cells(abs), cols, wrapped ? Painter::Trim::none : Painter::Trim::trailing);
        if (printed < cols) {
            p.plain();
            out += "\x1b[K";
        }
        if (abs + 1 < last && !(wrapped && printed == cols)) {
            p.plain();
            out += "\r\n";
        }
    }
    p.plain();
}

void paint_modes(std::string &out, const Screen &s) {
    out += s.cursor_shown() ? "\x1b[?25h" : "\x1b[?25l";
    using Shape = Screen::CursorShape;
    if (const auto st = s.cursor_style(); st == Screen::CursorStyle{}) {
        out += "\x1b[0 q";  // the terminal's own default shape
    } else {
        const int base = st.shape == Shape::block ? 1 : st.shape == Shape::underline ? 3 : 5;
        out += "\x1b[";
        num(out, base + (st.blink ? 0 : 1));
        out += " q";
    }
    out += s.bracketed_paste() ? "\x1b[?2004h" : "\x1b[?2004l";
    out += s.app_cursor_keys() ? "\x1b[?1h" : "\x1b[?1l";
    out += s.app_keypad() ? "\x1b=" : "\x1b>";
    // the mouse: everything off, then what's on (each mode replaces the last)
    out += "\x1b[?9l\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1005l\x1b[?1006l\x1b[?1015l\x1b[?1016l";
    const MouseContext mc = s.mouse_context();
    switch (mc.tracking) {
        case MouseTracking::off: break;
        case MouseTracking::x10: out += "\x1b[?9h"; break;
        case MouseTracking::normal: out += "\x1b[?1000h"; break;
        case MouseTracking::button: out += "\x1b[?1002h"; break;
        case MouseTracking::any: out += "\x1b[?1003h"; break;
    }
    if (mc.encoding != MouseEncoding::legacy) {
        out += "\x1b[?";
        num(out, static_cast<long>(mc.encoding));
        out += 'h';
    }
    out += s.focus_reporting() ? "\x1b[?1004h" : "\x1b[?1004l";
    out += "\x1b[=";
    num(out, s.kitty_keyboard_flags());
    out += ";1u";
    if (const int mok = s.modify_other_keys(); mok) {
        out += "\x1b[>4;";
        num(out, mok);
        out += 'm';
    } else {
        out += "\x1b[>4m";  // (the terminal's own setting)
    }
}

void place_cursor(std::string &out, const Screen &s, int top, int left) {
    const Pos c = s.cursor();
    move_to(out, top + std::min<int>(c.row.v, s.size().rows - 1), left + std::min<int>(c.col.v, s.size().cols - 1));
}

void neutral_state(std::string &out, const Screen &s) {
    const Screen::CursorState st = s.cursor_state();
    out += "\x1b[?25l";
    if (st.insert) out += "\x1b[4l";
    if (st.lr_margins) out += "\x1b[?69l";
    if (st.origin) out += "\x1b[?6l";
    if (st.link) out += "\x1b]8;;\x1b\\";
    out += "\x1b(B\x0f\x1b[0m";
}

void paint_cursor_state(std::string &out, const Screen &s) {
    const Screen::CursorState st = s.cursor_state();
    const int row = st.pos.row.v, col = st.pos.col.v;  // 0-based, absolute
    if (st.lr_margins) {
        out += "\x1b[?69h\x1b[";
        num(out, st.left + 1);
        out.push_back(';');
        num(out, st.right + 1);
        out.push_back('s');
    }
    if (st.origin) out += "\x1b[?6h";  // (homes the cursor: placed next)
    // CUP is relative to the region / margins in origin mode
    const int top = st.origin ? st.top : 0, left = st.origin && st.lr_margins ? st.left : 0;
    if (st.wrap_pending && st.autowrap) {
        // A pending wrap can't be set directly: re-create it as a terminal
        // does, by writing the last column's glyph again (ASCII in GL and
        // insert off here, so it lands as itself).
        const auto cells = s.row(Row{row});
        int at = col;
        if (at >= 1 && static_cast<std::size_t>(at) < cells.size() && cells[static_cast<std::size_t>(at)].spacer()) --at;
        move_to(out, row - top, at - left);
        if (static_cast<std::size_t>(at) < cells.size()) {
            const Cell &c = cells[static_cast<std::size_t>(at)];
            sgr(out, c.pen);
            if (const std::string_view uri = s.link_uri(c.link); !uri.empty()) open_link(out, uri);
            append_utf8(out, c.cp < 0x20 || c.cp == 0x7f ? U' ' : c.cp);
            for (const char32_t mk : s.marks_of(c)) append_utf8(out, mk);
            if (c.link) out += "\x1b]8;;\x1b\\";
        }
    } else {
        move_to(out, row - top, col - left);
    }
    sgr(out, st.pen);
    if (const std::string_view uri = s.link_uri(st.link); !uri.empty()) open_link(out, uri);
    if (st.insert) out += "\x1b[4h";
    out += st.g0_graphics ? "\x1b(0" : "\x1b(B";
    out += st.g1_graphics ? "\x1b)0" : "\x1b)B";
    out += st.use_g1 ? '\x0e' : '\x0f';
    if (st.visible) out += "\x1b[?25h";
}

}  // namespace toe::term
