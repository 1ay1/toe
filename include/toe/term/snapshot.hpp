// SPDX-License-Identifier: MIT
//
// toe::term::vt_snapshot -- THP's `vt` snapshot (docs/THP.md §6), the format
// every host MUST be able to serve and every terminal can read, because it is
// only VT: bytes that, fed to a terminal in its initial state at the model's
// size, recreate
//
//   * the history the model holds, soft wraps kept (the terminal can reflow),
//   * the screen, cell for cell (paint.hpp's contract: glyph, width, pen,
//     combining marks, hyperlink target),
//   * the modes, the scroll region, DECAWM, DECSCNM, the window/icon title,
//   * the cursor -- place, pen, open link, insert, charsets, a pending wrap,
//   * and, when a program is on the alternate screen, the primary screen
//     under it with its history, so the program's exit lands where it would.
//
// Checked by tests/paint_test.cpp (feed the snapshot into a fresh model and
// compare screen, history, modes, cursor and title, on and off the alt screen).

#ifndef TOE_TERM_SNAPSHOT_HPP
#define TOE_TERM_SNAPSHOT_HPP

#include <string>

#include "toe/term/update.hpp"

namespace toe::term {

/// The `vt` snapshot of `m` (see above). Size: about the text it holds plus
/// the escapes its pens need.
[[nodiscard]] std::string vt_snapshot(const Model &m);

/// ...with the newest `history` rows of its history alone (0: the screen and
/// nothing above it). For a host that skips a slow link ahead (THP §7): the
/// screen now is a few KB, the screen with ten thousand lines above it is
/// megabytes, and the whole follows once the link has caught up.
[[nodiscard]] std::string vt_snapshot(const Model &m, std::size_t history);

}  // namespace toe::term

#endif  // TOE_TERM_SNAPSHOT_HPP
