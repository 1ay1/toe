// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Painting: a Screen back into the bytes that would draw it — the inverse of
// feed_output().
//
// feed_output() turns a program's bytes into a Screen. A host that shows
// that Screen on ANOTHER terminal — a multiplexer attaching, switching tabs,
// redrawing a pane, catching up a client that fell behind — needs the other
// direction: the cells, pens, combining marks, hyperlinks and modes, as
// escape sequences a real terminal draws. That is this header.
//
// The contract, checked by tests/paint_test.cpp: feed what these functions
// write into a fresh Model of the same size, and every cell DRAWS THE SAME
// (draws_same() below: glyph, width, pen, marks, link target -- except that
// a blank which prints nothing a cleared cell wouldn't may come back as a
// cleared cell, its pen reset: trailing ones are erased, not written, so a
// replayed line is as long as its text and the terminal can reflow it), the
// modes are the same, and so is the cursor. Nothing is guessed from a
// palette: an indexed colour stays an index, the default stays the
// default -- the terminal that draws it resolves them with its own theme,
// as it would have drawn the program's bytes.
//
// Layers, lowest first:
//   sgr()            one pen as SGR
//   Painter          rows of cells, tracking the pen (and the open link) so a
//                    run in one style costs one SGR
//   paint_rows()     viewport rows, each at its place, blanks to the edge
//   paint_lines()    history + screen as ordinary lines, soft wraps kept, so
//                    they land in the terminal's own scrollback and reflow
//   paint_modes()    the modes a program set that change what the terminal
//                    does (cursor, keys, mouse, paste, focus, keyboard flags)
//   place_cursor()
//
// Policy is the host's: whether to bracket output in synchronized updates,
// what the window title says, how much history to replay, where a pane sits.

#ifndef TOE_TERM_PAINT_HPP
#define TOE_TERM_PAINT_HPP

#include <cstdint>
#include <span>
#include <string>

#include "toe/term/cell.hpp"
#include "toe/term/screen.hpp"

namespace toe::term {

/// SGR for `p`, from a reset: `CSI 0 ; ... m`. Indexed colours 0-15 use the
/// short forms (30-37, 90-97) every terminal knows; 16-255 and true colour
/// the extended ones; underline style and colour as kitty / VTE spell them.
void sgr(std::string &out, const Pen &p);

/// `ch` as UTF-8.
void append_utf8(std::string &out, char32_t ch);

/// Writes rows of a Screen's cells as terminal bytes, keeping the pen it
/// last set (and the hyperlink it last opened) so consecutive cells in one
/// style cost nothing extra. Write rows, then call plain() before anything
/// that assumes a plain pen (erasing, moving to a place that isn't yours).
class Painter {
public:
    Painter(std::string &out, const Screen &s) noexcept : out_{out}, s_{s} {}
    Painter(const Painter &) = delete;
    Painter &operator=(const Painter &) = delete;

    /// How a row ends.
    enum class Trim : std::uint8_t {
        trailing,  // drop trailing cells that print nothing a blank wouldn't
        none,      // write every cell up to the width (a soft-wrapped row; a highlight)
    };

    /// Write `cells` from the cursor, never wider than `width` columns (a
    /// wide glyph that wouldn't fit is left off). Returns the columns written.
    int row(std::span<const Cell> cells, int width, Trim trim = Trim::trailing);

    /// Back to the default pen, the open link closed.
    void plain();

private:
    std::string &out_;
    const Screen &s_;
    Pen pen_{};
    std::uint16_t link_ = 0;
};

/// A cell that prints nothing a blank wouldn't: safe to drop at a row's end
/// (an erase to the edge draws the same).
[[nodiscard]] bool trimmable(const Cell &c) noexcept;

/// Whether two cells (each read with its own Screen's marks and links)
/// look the same on a terminal: the equality paint's contract promises.
[[nodiscard]] bool draws_same(const Screen &sa, const Cell &a, const Screen &sb, const Cell &b) noexcept;

/// Viewport rows [first, last] of `s`, each at its own place: row r at
/// screen row `top + r`, from column `left`, `width` columns wide (-1: the
/// screen's width). What a row doesn't fill is erased -- `width` columns,
/// never past them (ECH, not EL), so a pane never erases its neighbour.
/// Rows past the screen's last are drawn blank. Ends with a plain pen.
void paint_rows(std::string &out, const Screen &s, int first, int last, int top = 0, int left = 0, int width = -1);

/// History and screen rows [first, last) (absolute, see
/// Screen::viewport_to_abs) as ordinary lines from the cursor: CRLF between
/// rows, none after a soft-wrapped row that was written whole -- so the
/// terminal re-wraps them on its next resize, as it does its own lines. On
/// the primary screen only (the alternate one has no history).
void paint_lines(std::string &out, const Screen &s, std::int64_t first, std::int64_t last);

/// The modes a program set that change what the terminal does: cursor
/// visibility and shape, bracketed paste, cursor keys, keypad, mouse
/// tracking and encoding, focus reports, kitty keyboard flags,
/// modifyOtherKeys. Every one is stated, set or reset, so the terminal
/// ends up as the Screen is whatever it was doing before.
void paint_modes(std::string &out, const Screen &s);

/// CUP to the Screen's cursor, offset by (top, left) for a screen drawn
/// away from the top-left corner.
void place_cursor(std::string &out, const Screen &s, int top = 0, int left = 0);

/// A known state to draw in, from whatever the Screen left: cursor hidden,
/// insert off, margins and origin mode off, ASCII in GL, plain pen, no link
/// open. Only what isn't so already is sent. The scroll region is left as
/// it is (setting it homes the cursor); draw with absolute positions.
void neutral_state(std::string &out, const Screen &s);

/// Back from neutral_state() to exactly where the Screen is: margins,
/// origin mode, the cursor -- with its pending wrap re-created the way a
/// terminal makes one, by writing the last column's glyph again -- pen,
/// open link, insert mode, character sets, cursor visibility. A host
/// drawing between a program's bytes calls the pair around its own drawing
/// and the program never knows: its next byte lands where it would have.
/// Unlike DECSC/DECRC this doesn't touch the program's saved-cursor slot.
void paint_cursor_state(std::string &out, const Screen &s);

/// CUP to 0-based (row, col).
void move_to(std::string &out, int row, int col);

}  // namespace toe::term

#endif  // TOE_TERM_PAINT_HPP
