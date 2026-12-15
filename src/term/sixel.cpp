// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Sixel (DEC VT3xx graphics, DCS P1;P2;P3 q ... ST): colour registers in RGB
// and DEC's HLS, private or shared between images (mode 1070), raster
// attributes (the pixel aspect and the image's size), the background select
// (P2=1: unset pixels stay transparent; else register 0's colour), repeats,
// graphics CR / NL.

#include "graphics_internal.hpp"

#include "toe/core/types.hpp" // push_digit

#include <algorithm>
#include <cmath>
#include <cstring>

namespace toe::term {

namespace {

constexpr int kMaxPixels = 16 << 20;   // a canvas bigger than this is not drawn

std::uint32_t pack(int r, int g, int b) {
    return (static_cast<std::uint32_t>(std::clamp(r, 0, 255)) << 24) | (static_cast<std::uint32_t>(std::clamp(g, 0, 255)) << 16) |
           (static_cast<std::uint32_t>(std::clamp(b, 0, 255)) << 8) | 0xFFu;
}

// The VT340's default sixel colours (percent).
void default_registers(std::vector<std::uint32_t> &reg, int n) {
    static const int k[16][3] = {
        {0, 0, 0},    {20, 20, 80}, {80, 13, 13}, {20, 80, 20}, {80, 20, 80}, {20, 80, 80},
        {80, 80, 20}, {53, 53, 53}, {26, 26, 26}, {33, 33, 60}, {60, 26, 26}, {33, 60, 33},
        {60, 33, 60}, {33, 60, 60}, {60, 60, 33}, {80, 80, 80},
    };
    reg.assign(static_cast<std::size_t>(n), pack(0, 0, 0));
    for (int i = 0; i < 16 && i < n; ++i)
        reg[static_cast<std::size_t>(i)] = pack(k[i][0] * 255 / 100, k[i][1] * 255 / 100, k[i][2] * 255 / 100);
}

// DEC HLS: hue 0 is blue, 120 red, 240 green; lightness, saturation 0..100.
std::uint32_t from_hls(int h, int l, int s) {
    const double hue = std::fmod(static_cast<double>(h) + 240.0, 360.0) / 360.0;
    const double L = std::clamp(l, 0, 100) / 100.0, S = std::clamp(s, 0, 100) / 100.0;
    if (S <= 0.0) {
        const int v = static_cast<int>(std::lround(L * 255));
        return pack(v, v, v);
    }
    const double q = L < 0.5 ? L * (1 + S) : L + S - L * S;
    const double p = 2 * L - q;
    const auto ch = [&](double t) {
        if (t < 0) t += 1;
        if (t > 1) t -= 1;
        if (t < 1.0 / 6) return p + (q - p) * 6 * t;
        if (t < 0.5) return q;
        if (t < 2.0 / 3) return p + (q - p) * (2.0 / 3 - t) * 6;
        return p;
    };
    return pack(static_cast<int>(std::lround(ch(hue + 1.0 / 3) * 255)), static_cast<int>(std::lround(ch(hue) * 255)),
                static_cast<int>(std::lround(ch(hue - 1.0 / 3) * 255)));
}

} // namespace

void Graphics::set_sixel_registers(int n) noexcept {
    sixel_registers_ = std::clamp(n, 2, 4096);
    sixel_shared_.clear();
}

bool Graphics::handle_sixel(std::string_view params, std::string_view data, const GfxContext &ctx, bool at_origin) {
    last_placed_.reset();
    // P1;P2;P3 q -- P2 = 1: pixels no sixel sets stay transparent
    int pv[3] = {0, 0, 0};
    {
        int n = 0;
        for (char ch : params) {
            if (ch >= '0' && ch <= '9') { if (n < 3) push_digit(pv[n], ch); }
            else if (ch == ';') ++n;
        }
    }
    const bool transparent = pv[1] == 1;

    const int nreg = sixel_registers_;
    std::vector<std::uint32_t> local;
    std::vector<std::uint32_t> &reg = sixel_private_ ? local : sixel_shared_;
    if (reg.size() != static_cast<std::size_t>(nreg)) default_registers(reg, nreg);

    std::vector<std::uint8_t> canvas;   // RGBA, alpha 0 = never set
    int cw = 0, chh = 0;                // canvas size
    int px = 0, band = 0, cur = 0;
    int aspect = 1;                      // pixel rows a sixel bit covers
    int raster_w = 0, raster_h = 0;
    int max_x = -1, max_y = -1;
    bool too_big = false;

    const auto grow = [&](int nx, int ny) {   // make (nx, ny) addressable
        if (nx < cw && ny < chh) return true;
        const int ncw = std::max(cw, std::max(nx + 1, cw * 3 / 2));
        const int nch = std::max(chh, ny + 1 + 6 * aspect);
        if (nx >= gfx::kMaxSide || ny >= gfx::kMaxSide || static_cast<long long>(ncw) * nch > kMaxPixels) {
            too_big = true;
            return false;
        }
        std::vector<std::uint8_t> nn(static_cast<std::size_t>(ncw) * static_cast<std::size_t>(nch) * 4, 0);
        for (int y = 0; y < chh; ++y)
            std::memcpy(nn.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(ncw) * 4,
                        canvas.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(cw) * 4, static_cast<std::size_t>(cw) * 4);
        canvas.swap(nn);
        cw = ncw;
        chh = nch;
        return true;
    };
    const auto put = [&](int bits, int count) {
        if (bits == 0) { px += count; return; }
        const std::uint32_t c = reg[static_cast<std::size_t>(cur)];
        const std::uint8_t rgba[4] = {static_cast<std::uint8_t>(c >> 24), static_cast<std::uint8_t>(c >> 16),
                                      static_cast<std::uint8_t>(c >> 8), 0xFF};
        for (int b = 0; b < 6; ++b) {
            if ((bits & (1 << b)) == 0) continue;
            const int y0 = band + b * aspect;
            if (!grow(px + count - 1, y0 + aspect - 1)) return;
            for (int yy = y0; yy < y0 + aspect; ++yy) {
                std::uint8_t *d = canvas.data() + (static_cast<std::size_t>(yy) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(px)) * 4;
                for (int i = 0; i < count; ++i, d += 4) std::memcpy(d, rgba, 4);
            }
            max_y = std::max(max_y, y0 + aspect - 1);
        }
        max_x = std::max(max_x, px + count - 1);
        px += count;
    };
    const auto number = [&](std::size_t &i) {
        int v = 0;
        while (i < data.size() && data[i] >= '0' && data[i] <= '9') push_digit(v, data[i++]);
        return v;
    };
    const auto numbers = [&](std::size_t &i, int *out, int max) {
        int n = 0;
        for (;;) {
            const int v = number(i);
            if (n < max) out[n] = v;
            ++n;
            if (i < data.size() && data[i] == ';') { ++i; continue; }
            break;
        }
        return n;
    };

    bool raster_seen = false;
    for (std::size_t i = 0; i < data.size() && !too_big;) {
        const char ch = data[i];
        if (ch >= '?' && ch <= '~') {
            put(ch - '?', 1);
            ++i;
        } else if (ch == '!') {   // !Pn <sixel>: repeat
            ++i;
            const int rep = std::clamp(number(i), 1, gfx::kMaxSide);
            if (i < data.size() && data[i] >= '?' && data[i] <= '~') put(data[i++] - '?', rep);
        } else if (ch == '#') {   // #Pc select, #Pc;Pu;Px;Py;Pz define
            ++i;
            int v[5] = {0, 0, 0, 0, 0};
            const int n = numbers(i, v, 5);
            const int idx = ((v[0] % nreg) + nreg) % nreg;
            if (n >= 5) {
                if (v[1] == 1) reg[static_cast<std::size_t>(idx)] = from_hls(v[2], v[3], v[4]);
                else if (v[1] == 2)
                    reg[static_cast<std::size_t>(idx)] = pack(std::clamp(v[2], 0, 100) * 255 / 100, std::clamp(v[3], 0, 100) * 255 / 100,
                                                              std::clamp(v[4], 0, 100) * 255 / 100);
            }
            cur = idx;
        } else if (ch == '"') {   // "Pan;Pad;Ph;Pv: raster attributes
            ++i;
            int v[4] = {0, 0, 0, 0};
            const int n = numbers(i, v, 4);
            if (!raster_seen && max_x < 0) {   // only before any pixel
                if (n >= 2 && v[0] > 0 && v[1] > 0) aspect = std::clamp((v[0] + v[1] / 2) / v[1], 1, 10);
                if (n >= 4) {
                    raster_w = std::clamp(v[2], 0, gfx::kMaxSide);
                    raster_h = std::clamp(v[3], 0, gfx::kMaxSide);
                    if (raster_w > 0 && raster_h > 0 && static_cast<long long>(raster_w) * raster_h <= kMaxPixels)
                        grow(raster_w - 1, raster_h - 1);
                }
            }
            raster_seen = true;
        } else if (ch == '$') {   // graphics CR
            px = 0;
            ++i;
        } else if (ch == '-') {   // graphics NL: the next band
            px = 0;
            band += 6 * aspect;
            ++i;
        } else {
            ++i;   // anything else (whitespace, stray bytes) is ignored
        }
    }
    if (too_big && max_x < 0) return false;
    const int w = std::max(max_x + 1, raster_w), h = std::max(max_y + 1, raster_h);
    if (w <= 0 || h <= 0 || canvas.empty()) return false;
    if (!grow(w - 1, h - 1)) return false;

    Image img;
    img.width = w;
    img.height = h;
    img.rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
    for (int y = 0; y < h; ++y)
        std::memcpy(img.rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4,
                    canvas.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(cw) * 4, static_cast<std::size_t>(w) * 4);
    if (!transparent) {   // unset pixels take register 0's colour
        const std::uint32_t c = reg[0];
        const std::uint8_t bg[4] = {static_cast<std::uint8_t>(c >> 24), static_cast<std::uint8_t>(c >> 16),
                                    static_cast<std::uint8_t>(c >> 8), 0xFF};
        for (std::size_t o = 0; o < img.rgba.size(); o += 4)
            if (img.rgba[o + 3] == 0) std::memcpy(img.rgba.data() + o, bg, 4);
    }
    Image &stored = store(std::move(img));
    Placement pl;
    pl.image = stored.key;
    pl.row = at_origin ? 0 : ctx.cursor_row;
    pl.col = at_origin ? 0 : ctx.cursor_col;
    pl.sixel = true;
    const Geometry g = layout(pl, std::max(ctx.cell_w, 1), std::max(ctx.cell_h, 1));
    place(std::move(pl));
    last_placed_ = Placed{g.rows, g.cols, !at_origin, true, false};
    ++revision_;
    return true;
}

} // namespace toe::term
