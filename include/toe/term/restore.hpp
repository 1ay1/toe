// SPDX-License-Identifier: MIT
//
// toe::term restore -- what a terminal holds beyond its cells and modes, as
// VT, so a host that moves a terminal (a multiplexer's attach, hand's keeper
// handing a tab to a new window) gives it ALL back:
//
//   * the colours the program set (OSC 4/10/11/12, 5, 13-19 and resets)
//   * its kitty keyboard flag stack (CSI = u, CSI > u), not just the top
//   * the tab stops it set (TBC, HTS)
//   * its progress (OSC 9;4)
//   * the shell's command marks: every block's prompt, input, output and
//     end rows, exit code, folder and timing (toe's own OSC "toe;cmdlog",
//     which other terminals ignore)
//   * its pictures (kitty, sixel, iTerm2): each image as a kitty
//     transmission, then toe's OSC "toe;picture" puts back its placements,
//     history ones included (newest first, up to 32 MiB of pixels)
//
// pack()'s tail and vt_snapshot() both carry it (tests/reattach_test.cpp
// holds them to it). This is the part multiplexers drop: after `tmux attach`
// your prompt marks, a program's colours and its keyboard mode are gone.

#ifndef TOE_TERM_RESTORE_HPP
#define TOE_TERM_RESTORE_HPP

#include <string>
#include <string_view>

#include "toe/term/update.hpp"

namespace toe::term {

/// Append the VT that restores the above on a fresh terminal of the same
/// screen. Paint it after the modes and BEFORE the cursor (tab stops move it).
void paint_restore(std::string &out, const Model &m);

/// The "toe;cmdlog;..." OSC's payload (after "toe;cmdlog;"), into `m`.
/// False when it isn't one (nothing changes).
bool apply_cmdlog(Model &m, std::string_view payload);

/// The pictures of `s` (the screen in front), as above. paint_restore paints them.
void paint_pictures(std::string &out, const Screen &s);
/// The "toe;picture;..." OSC's payload, into `m`. False when it isn't one.
bool apply_picture(Model &m, std::string_view payload);

}  // namespace toe::term

#endif
