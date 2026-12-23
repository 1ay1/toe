// SPDX-License-Identifier: MIT
//
// toe::term pack -- a terminal's contents in toe's own terms, for a host to
// save or hand over and load back WITHOUT parsing a byte of VT.
//
// paint_* (paint.hpp) turns a screen into terminal bytes; feeding them to a
// fresh Model gives the same screen back. That's the universal encoding, but
// it costs twice: painting walks every cell into escape sequences, and the
// parser walks every byte back -- ~0.4 us a line each way, so a 10k-line
// scrollback is milliseconds, and a host with many tabs pays it per tab.
//
// A pack is the cells themselves, written compactly, and unpacked straight
// into the history log and the grid -- no parser, no wrapping, no scrolling:
//
//     pack     := "\0TOEpk1" varint(cols) varint(rows) varint(history)
//                 row{history} row{rows} varint(tail) tail
//                 [ 0x01 row{rows} varint(tail) tail ]      on the alternate screen: the program's own
//     row      := varint(cells << 1 | soft) op*        (cells: trailing blanks dropped unless soft)
//     op       := 0x01 varint(n) utf8{n}               n cells, width 1, no marks, the current pen + link
//               | 0x02 u8(mask) part*                  the pen from here on: only its parts that aren't
//                                                       the default (fg bg underline-colour attrs style)
//               | 0x03 varint(len) bytes(len)          the hyperlink from here on ("" = none)
//               | 0x04 varint(cp) u8(width) varint(n) varint(mark){n}   one cell of any other kind
//     tail     := VT: scroll region, modes, cursor state, title (one screen's
//                 worth; the primary's ends switching to the alternate screen when
//                 the program's block follows)
//
// Every row starts with a plain pen and no link, so a row's bytes don't
// depend on its neighbours: a host can pack each history row once, as it
// scrolls in, and assemble a pack from the pieces it kept (pack_begin,
// pack_row, pack_end) -- what saving a busy terminal costs is then what changed.
//
// Unpacking gives what feeding paint_lines + the tail would: the same cells,
// soft wraps, cursor, modes and title (tests/pack_test.cpp holds it to that).
// It is a format for a host's own round trip, versioned by its magic: a pack
// a toe doesn't know is refused (unpack returns false), never misread.

#ifndef TOE_TERM_PACK_HPP
#define TOE_TERM_PACK_HPP

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "toe/term/cell.hpp"
#include "toe/term/update.hpp"

namespace toe::term {

inline constexpr std::string_view kPackMagic{"\0TOEpk1", 7};

/// Does `s` start like a pack (rather than terminal bytes)?
[[nodiscard]] inline bool is_packed(std::string_view s) noexcept { return s.starts_with(kPackMagic); }

/// The grid a pack was made at, read from its head alone ({0, 0}: not a
/// pack). unpack() sizes the model to it while it loads: a host that takes a
/// pack from a peer it does not trust checks this first.
[[nodiscard]] Extent pack_size(std::string_view packed) noexcept;

/// The whole model: every history row, the grid, the tail. On the alternate
/// screen, the screen under it (with its history) as it'll be when the
/// program leaves, then the program's own screen.
[[nodiscard]] std::string pack(const Model &m);

/// In pieces, for a host that caches packed history rows (primary screen
/// only: on the alternate screen, pack() the whole). pack_begin() says how
/// many history rows follow; then that many pack_row()s, oldest first; then
/// pack_end() adds the grid and the tail.
void pack_begin(std::string &out, const Model &m, std::size_t history_rows);
/// One row, self-contained: its cells (trailing blanks dropped unless
/// `soft`: it continues on the next row). `s` resolves its links and marks.
void pack_row(std::string &out, const Screen &s, std::span<const Cell> cells, bool soft);
void pack_end(std::string &out, const Model &m);

/// Replace `m`'s contents (history, grid, cursor, modes, title) with a pack.
/// The model keeps its size (a pack of another is reflowed to it) and its
/// history cap. `state` false: the cells only -- history and the primary
/// grid, not the modes, cursor or title of what wrote them (a host showing a
/// dead program's output under a new one). False: not a pack, or damaged --
/// `m` then holds whatever was read before the damage, never a half-written
/// cell.
[[nodiscard]] bool unpack(Model &m, std::string_view packed, bool state = true);

} // namespace toe::term

#endif // TOE_TERM_PACK_HPP
