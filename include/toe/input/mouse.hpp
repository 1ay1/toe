// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Mouse encoding — the bytes a terminal sends a program for a mouse event,
// in whichever of xterm's reporting modes the program asked for.
//
// The keyboard's counterpart (keymap.hpp): a host that relays input to a
// program -- a multiplexer forwarding a click into a pane -- encodes it here,
// per the modes the program set (which the Screen records: Screen::
// mouse_context()). Like encode_key, no allocation: the bytes go into a
// caller-owned buffer and come back as a span.
//
// The report is xterm's own vocabulary, the button code SGR mode carries:
//   0-2 left / middle / right,  3 none (motion with no button)
//   +4 shift, +8 alt, +16 ctrl
//   +32 motion,  +64 the wheel (64 up, 65 down, 66 / 67 left / right),
//   +128 the extra buttons (8-11)
// with 1-based cell coordinates. Release is a flag: SGR says it with a final
// 'm', the legacy encodings with button 3.

#ifndef TOE_INPUT_MOUSE_HPP
#define TOE_INPUT_MOUSE_HPP

#include <array>
#include <cstdint>
#include <span>

namespace toe {

/// Which events the program asked to hear about (DECSET 9 / 1000 / 1002 / 1003).
enum class MouseTracking : std::uint8_t {
    off,
    x10,     // 9:    presses only, no modifiers
    normal,  // 1000: presses and releases (and the wheel)
    button,  // 1002: ...and motion while a button is held
    any,     // 1003: ...and all motion
};

/// How it wants them spelled (DECSET 1005 / 1006 / 1015 / 1016; none = legacy).
enum class MouseEncoding : std::uint16_t {
    legacy = 0,         // CSI M Cb Cx Cy, one byte each: coordinates up to 223
    utf8 = 1005,        // the same, coordinates as UTF-8: up to 2015
    sgr = 1006,         // CSI < b ; x ; y M/m
    urxvt = 1015,       // CSI Cb ; x ; y M
    sgr_pixels = 1016,  // SGR with pixel coordinates (a cell-only host reports cells)
};

struct MouseContext {
    MouseTracking tracking = MouseTracking::off;
    MouseEncoding encoding = MouseEncoding::legacy;
};

/// One mouse event, in xterm's terms (see the top of this file).
struct MouseReport {
    int button = 0;   // the SGR button code: button + modifiers + motion / wheel bits
    int col = 1;      // 1-based
    int row = 1;      // 1-based
    bool release = false;
};

/// Large enough for the longest form: CSI < 255 ; 99999 ; 99999 M.
using MouseBuf = std::array<char, 32>;

/// Encode `r` as the program asked (`ctx`) into `buf`. Empty when the
/// program's mode doesn't report this kind of event (motion in normal
/// mode, a release in X10 mode), or when the encoding can't say where it
/// happened (a legacy report past column 223) -- xterm sends nothing then.
[[nodiscard]] std::span<const char> encode_mouse(const MouseReport &r, const MouseContext &ctx,
                                                 MouseBuf &buf) noexcept;

}  // namespace toe

#endif  // TOE_INPUT_MOUSE_HPP
