// SPDX-License-Identifier: LGPL-2.0-or-later
//
// iTerm2's inline images (OSC 1337 ; File=<args>:<base64 file>), as iTerm2,
// WezTerm, mintty and Konsole take them: width / height in cells, px, % of
// the screen or auto; preserveAspectRatio; inline=1 (0 is a download, which
// a terminal grid does not do); doNotMoveCursor (WezTerm's). And the
// multipart form for big files: MultipartFile=<args>, FilePart=<b64>...,
// FileEnd.

#include "graphics_internal.hpp"

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <cmath>
#include <cstdlib>

namespace toe::term {

namespace {

struct Size {
    enum Kind { automatic, cells, pixels, percent } kind{automatic};
    double v{0};
};

Size parse_size(std::string_view s) {
    Size r;
    if (s.empty() || s == "auto") return r;
    // strtod, not floating-point from_chars: Apple's libc++ marks that one
    // unavailable below macOS 26. A size must lead with a digit or '.', which
    // keeps strtod's "inf", "nan" and signs out; hex floats are refused below.
    if (s.front() < '0' || s.front() > '9') {
        if (s.front() != '.') return r;
    }
    const std::string text{s};
    if (text.size() > 1 && (text[1] == 'x' || text[1] == 'X')) return r;   // hex float
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || errno == ERANGE || !std::isfinite(v) || v <= 0) return r;
    const std::string_view unit = s.substr(static_cast<std::size_t>(end - text.c_str()));
    if (unit.empty()) r.kind = Size::cells;
    else if (unit == "px") r.kind = Size::pixels;
    else if (unit == "%") r.kind = Size::percent;
    else return r;
    r.v = v;
    return r;
}

} // namespace

bool Graphics::handle_iterm_file(std::string_view body, const GfxContext &ctx) {
    last_placed_.reset();
    const auto colon = body.find(':');
    if (colon == std::string_view::npos) return false;
    const std::string_view args = body.substr(0, colon), b64 = body.substr(colon + 1);
    Size want_w, want_h;
    bool keep_aspect = true, is_inline = false, stay = false;
    std::size_t i = 0;
    while (i <= args.size()) {
        std::size_t semi = args.find(';', i);
        if (semi == std::string_view::npos) semi = args.size();
        const std::string_view kv = args.substr(i, semi - i);
        i = semi + 1;
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view k = kv.substr(0, eq), v = kv.substr(eq + 1);
        if (k == "width") want_w = parse_size(v);
        else if (k == "height") want_h = parse_size(v);
        else if (k == "preserveAspectRatio") keep_aspect = v != "0";
        else if (k == "inline") is_inline = v == "1";
        else if (k == "doNotMoveCursor") stay = v == "1";
    }
    if (!is_inline) return false;   // a download: not for the grid
    const std::vector<std::uint8_t> bytes = gfx::b64_decode(b64);
    if (bytes.empty()) return false;
    Image img;
    const auto sane = [&](int w, int h) { return w > 0 && h > 0 && w <= gfx::kMaxSide && h <= gfx::kMaxSide; };
    bool got = false;
    if (const FramesDecoder &fd = gfx::frames_decoder()) {
        std::vector<std::vector<std::uint8_t>> frames;
        std::vector<int> delays;
        int w = 0, h = 0;
        if (fd(bytes.data(), bytes.size(), w, h, frames, delays) && sane(w, h) && !frames.empty()) {
            const std::size_t need = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4;
            if (std::ranges::all_of(frames, [&](const auto &f) { return f.size() == need; })) {
                img.width = w;
                img.height = h;
                img.rgba = frames.front();
                if (frames.size() > 1) {   // it plays, forever, as iTerm2's do
                    for (std::size_t k = 0; k < frames.size(); ++k)
                        img.frames.push_back(Image::Frame{std::move(frames[k]), k < delays.size() ? std::max(delays[k], 1) : 100});
                    img.anim = Image::Anim::running;
                }
                got = true;
            }
        }
    }
    if (!got) {
        const PngDecoder &dec = gfx::image_decoder();
        if (!dec || !dec(bytes.data(), bytes.size(), img.width, img.height, img.rgba) || !sane(img.width, img.height) ||
            img.rgba.size() != static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height) * 4)
            return false;
    }
    const int cw = std::max(ctx.cell_w, 1), ch = std::max(ctx.cell_h, 1);
    const double screen_w = static_cast<double>(std::max(ctx.cols, 1)) * cw;
    const double screen_h = static_cast<double>(std::max(ctx.rows, 1)) * ch;
    const auto px = [&](const Size &s, int cell, double whole) -> double {
        switch (s.kind) {
        case Size::cells: return s.v * cell;
        case Size::pixels: return s.v;
        case Size::percent: return whole * s.v / 100.0;
        default: return 0;
        }
    };
    const double iw = img.width, ih = img.height;
    double w = px(want_w, cw, screen_w), h = px(want_h, ch, screen_h);
    if (w == 0 && h == 0) {   // auto: its own size, shrunk to fit the screen's width
        w = iw;
        h = ih;
        if (w > screen_w) {
            h = h * screen_w / w;
            w = screen_w;
        }
    } else if (w == 0) {
        w = keep_aspect ? iw * h / ih : iw;
    } else if (h == 0) {
        h = keep_aspect ? ih * w / iw : ih;
    } else if (keep_aspect) {   // inside the box, aspect kept
        const double s = std::min(w / iw, h / ih);
        w = iw * s;
        h = ih * s;
    }
    Image &stored = store(std::move(img));
    Placement pl;
    pl.image = stored.key;
    pl.row = ctx.cursor_row;
    pl.col = ctx.cursor_col;
    pl.inline_image = true;
    pl.dst_w = std::max(1, static_cast<int>(std::lround(w)));
    pl.dst_h = std::max(1, static_cast<int>(std::lround(h)));
    const Geometry g = layout(pl, cw, ch);
    place(std::move(pl));
    last_placed_ = Placed{g.rows, g.cols, !stay, false, true};
    ++revision_;
    return true;
}

bool Graphics::handle_iterm_part(std::string_view key, std::string_view value, const GfxContext &ctx) {
    if (key == "MultipartFile") {
        iterm_multipart_ = true;
        iterm_args_.assign(value);
        iterm_b64_.clear();
        return false;
    }
    if (!iterm_multipart_) return false;
    if (key == "FilePart") {
        if (iterm_b64_.size() + value.size() > quota_) {   // too big: dropped
            iterm_multipart_ = false;
            iterm_b64_.clear();
            return false;
        }
        iterm_b64_.append(value);
        return false;
    }
    if (key == "FileEnd") {
        iterm_multipart_ = false;
        std::string body = iterm_args_ + ":" + iterm_b64_;
        iterm_b64_.clear();
        iterm_args_.clear();
        return handle_iterm_file(body, ctx);
    }
    return false;
}

} // namespace toe::term
