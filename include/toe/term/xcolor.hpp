// SPDX-License-Identifier: LGPL-2.0-or-later
//
// X11 colour specifications (XParseColor), for OSC 4/5/10-19 colour control.
//
// xterm hands a colour string straight to Xlib, so the forms a terminal must
// accept are exactly Xlib's: names from rgb.txt, "#RGB".."#RRRRGGGGBBBB",
// "rgb:r/g/b", "rgbi:", and the Xcms device-independent spaces CIEXYZ,
// CIEuvY, CIExyY, CIELab, CIELuv and TekHVC. This is a port of the parts of
// Xlib that do that (see xcolor.cpp), so the same string gives the same
// colour as xterm does, to the bit.

#ifndef TOE_TERM_XCOLOR_HPP
#define TOE_TERM_XCOLOR_HPP

#include <cstdint>
#include <optional>
#include <string_view>

namespace toe::term {

// A colour as X reports it: 16 bits per channel.
struct XColor16 {
    std::uint16_t r = 0, g = 0, b = 0;
    constexpr bool operator==(const XColor16 &) const = default;
};

// Parse a colour spec exactly as Xlib's XParseColor does on a default
// TrueColor visual with 8 bits per channel, and return what xterm REPORTS
// for it: the 8-bit channel replicated to 16 bits (0xAB -> 0xABAB). Named
// colours are matched case-insensitively against rgb.txt as written.
[[nodiscard]] std::optional<XColor16> parse_x_color(std::string_view spec);

} // namespace toe::term

#endif // TOE_TERM_XCOLOR_HPP
