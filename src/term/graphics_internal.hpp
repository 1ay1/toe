// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Shared between the graphics translation units (not installed).

#ifndef TOE_SRC_TERM_GRAPHICS_INTERNAL_HPP
#define TOE_SRC_TERM_GRAPHICS_INTERNAL_HPP

#include "toe/term/graphics.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace toe::term::gfx {

inline constexpr int kMaxSide = 10000;          // px, either side (kitty's limit)
inline constexpr int kMaxChain = 16;            // relative placement depth
inline constexpr char32_t kPlaceholder = 0x10EEEE;

const PngDecoder &png_decoder();
const PngDecoder &image_decoder();
const FramesDecoder &frames_decoder();
const ZlibInflater &zlib_inflater();
bool media_allowed();

// Base64 as it streams in: `buf`/`bits` carry a partial quantum between
// chunks. Skips whitespace and padding.
void b64_feed(std::string_view in, std::vector<std::uint8_t> &out, std::uint32_t &buf, int &bits);
std::vector<std::uint8_t> b64_decode(std::string_view in);

// Read a client-named file (t=f, t=t) or shared memory object (t=s): `size`
// bytes (0: to the end) from `offset`. False on ANY failure -- the caller
// answers every one alike. A t=t file in a temp directory whose path says
// "tty-graphics-protocol" is deleted after.
bool read_media(char medium, const std::string &name, std::size_t size, std::size_t offset, std::size_t cap,
                std::vector<std::uint8_t> &out);

// The colours f=8/16 take when the host has set none.
const std::array<Rgb, 256> &default_colors();

// Put a w x h RGBA block onto an RGBA canvas (cw wide) at (x, y): source-
// over alpha blending, or a plain copy (`overwrite`).
void blit(std::vector<std::uint8_t> &canvas, int cw, const std::uint8_t *src, int w, int h, int src_stride, int x, int y,
          bool overwrite);

} // namespace toe::term::gfx

#endif
