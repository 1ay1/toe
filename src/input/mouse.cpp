// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Mouse encoding: see toe/input/mouse.hpp.

#include "toe/input/mouse.hpp"

#include <charconv>
#include <cstddef>

namespace toe {

namespace {

struct Out {
    MouseBuf &buf;
    std::size_t n = 0;
    void put(char c) noexcept {
        if (n < buf.size()) buf[n++] = c;
    }
    void put(const char *s) noexcept {
        while (*s) put(*s++);
    }
    void num(int v) noexcept {
        char tmp[12];
        const auto r = std::to_chars(tmp, tmp + sizeof tmp, v);
        for (const char *p = tmp; p != r.ptr; ++p) put(*p);
    }
    // A legacy coordinate or button byte: 32 + v. In UTF-8 mode (1005) a
    // value past 127 is a two-byte character.
    void legacy_byte(int v, bool utf8) noexcept {
        v += 32;
        if (utf8 && v >= 0x80) {
            put(static_cast<char>(0xC0 | (v >> 6)));
            put(static_cast<char>(0x80 | (v & 0x3F)));
        } else {
            put(static_cast<char>(v > 255 ? 255 : v));
        }
    }
    [[nodiscard]] std::span<const char> done() const noexcept { return {buf.data(), n}; }
};

}  // namespace

std::span<const char> encode_mouse(const MouseReport &r, const MouseContext &ctx, MouseBuf &buf) noexcept {
    using T = MouseTracking;
    using E = MouseEncoding;
    if (ctx.tracking == T::off) return {};
    int b = r.button;
    const bool motion = (b & 32) != 0;
    const bool wheel = (b & 64) != 0 && (b & 128) == 0;
    const bool held = (b & 3) != 3;  // motion with a button down
    // what the mode reports
    if (motion && !wheel) {
        if (ctx.tracking == T::button && !held) return {};
        if (ctx.tracking != T::any && ctx.tracking != T::button) return {};
    }
    if (ctx.tracking == T::x10) {
        if (r.release || wheel) return {};
        b &= 3;  // X10: no modifiers
    }
    // where: the legacy encoding puts a coordinate in one byte (32 + n), so
    // past 223 it can't be said (UTF-8 goes to 2015); xterm sends nothing
    const int limit = ctx.encoding == E::legacy ? 223 : ctx.encoding == E::utf8 ? 2015 : 1 << 30;
    if (r.col < 1 || r.row < 1 || r.col > limit || r.row > limit) return {};
    // a release in the encodings without a release form: button 3
    const int legacy_b = r.release && !wheel ? (b & ~3) | 3 : b;

    Out o{buf};
    switch (ctx.encoding) {
        case E::sgr:
        case E::sgr_pixels:  // (a cell-only host reports the cell's corner)
            o.put("\x1b[<");
            o.num(b);
            o.put(';');
            o.num(r.col);
            o.put(';');
            o.num(r.row);
            o.put(r.release ? 'm' : 'M');
            break;
        case E::urxvt:
            o.put("\x1b[");
            o.num(32 + legacy_b);
            o.put(';');
            o.num(r.col);
            o.put(';');
            o.num(r.row);
            o.put('M');
            break;
        case E::legacy:
        case E::utf8:
            o.put("\x1b[M");
            o.legacy_byte(legacy_b, false);  // (the button byte is never UTF-8 encoded)
            o.legacy_byte(r.col, ctx.encoding == E::utf8);
            o.legacy_byte(r.row, ctx.encoding == E::utf8);
            break;
        default:
            return {};
    }
    return o.done();
}

}  // namespace toe
