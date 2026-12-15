// SPDX-License-Identifier: LGPL-2.0-or-later
//
// The Screen's side of inline pictures: where each one is drawn this frame
// (placements, and kitty's Unicode placeholders -- U+10EEEE cells whose
// colours and diacritics name an image and a slice of it), the colours of
// palette-indexed images, and XTSMGRAPHICS.

#include "toe/term/screen.hpp"

#include "graphics_internal.hpp"

#include <algorithm>
#include <climits>
#include <map>

namespace toe::term {

namespace {

// kitty's rowcolumn-diacritics.txt: the n-th of these encodes the number n.
constexpr char32_t kDiacritics[] = {
    0x0305, 0x030D, 0x030E, 0x0310, 0x0312, 0x033D, 0x033E, 0x033F, 0x0346, 0x034A, 0x034B, 0x034C, 0x0350, 0x0351,
    0x0352, 0x0357, 0x035B, 0x0363, 0x0364, 0x0365, 0x0366, 0x0367, 0x0368, 0x0369, 0x036A, 0x036B, 0x036C, 0x036D,
    0x036E, 0x036F, 0x0483, 0x0484, 0x0485, 0x0486, 0x0487, 0x0592, 0x0593, 0x0594, 0x0595, 0x0597, 0x0598, 0x0599,
    0x059C, 0x059D, 0x059E, 0x059F, 0x05A0, 0x05A1, 0x05A8, 0x05A9, 0x05AB, 0x05AC, 0x05AF, 0x05C4, 0x0610, 0x0611,
    0x0612, 0x0613, 0x0614, 0x0615, 0x0616, 0x0617, 0x0657, 0x0658, 0x0659, 0x065A, 0x065B, 0x065D, 0x065E, 0x06D6,
    0x06D7, 0x06D8, 0x06D9, 0x06DA, 0x06DB, 0x06DC, 0x06DF, 0x06E0, 0x06E1, 0x06E2, 0x06E4, 0x06E7, 0x06E8, 0x06EB,
    0x06EC, 0x0730, 0x0732, 0x0733, 0x0735, 0x0736, 0x073A, 0x073D, 0x073F, 0x0740, 0x0741, 0x0743, 0x0745, 0x0747,
    0x0749, 0x074A, 0x07EB, 0x07EC, 0x07ED, 0x07EE, 0x07EF, 0x07F0, 0x07F1, 0x07F3, 0x0816, 0x0817, 0x0818, 0x0819,
    0x081B, 0x081C, 0x081D, 0x081E, 0x081F, 0x0820, 0x0821, 0x0822, 0x0823, 0x0825, 0x0826, 0x0827, 0x0829, 0x082A,
    0x082B, 0x082C, 0x082D, 0x0951, 0x0953, 0x0954, 0x0F82, 0x0F83, 0x0F86, 0x0F87, 0x135D, 0x135E, 0x135F, 0x17DD,
    0x193A, 0x1A17, 0x1A75, 0x1A76, 0x1A77, 0x1A78, 0x1A79, 0x1A7A, 0x1A7B, 0x1A7C, 0x1B6B, 0x1B6D, 0x1B6E, 0x1B6F,
    0x1B70, 0x1B71, 0x1B72, 0x1B73, 0x1CD0, 0x1CD1, 0x1CD2, 0x1CDA, 0x1CDB, 0x1CE0, 0x1DC0, 0x1DC1, 0x1DC3, 0x1DC4,
    0x1DC5, 0x1DC6, 0x1DC7, 0x1DC8, 0x1DC9, 0x1DCB, 0x1DCC, 0x1DD1, 0x1DD2, 0x1DD3, 0x1DD4, 0x1DD5, 0x1DD6, 0x1DD7,
    0x1DD8, 0x1DD9, 0x1DDA, 0x1DDB, 0x1DDC, 0x1DDD, 0x1DDE, 0x1DDF, 0x1DE0, 0x1DE1, 0x1DE2, 0x1DE3, 0x1DE4, 0x1DE5,
    0x1DE6, 0x1DFE, 0x20D0, 0x20D1, 0x20D4, 0x20D5, 0x20D6, 0x20D7, 0x20DB, 0x20DC, 0x20E1, 0x20E7, 0x20E9, 0x20F0,
    0x2CEF, 0x2CF0, 0x2CF1, 0x2DE0, 0x2DE1, 0x2DE2, 0x2DE3, 0x2DE4, 0x2DE5, 0x2DE6, 0x2DE7, 0x2DE8, 0x2DE9, 0x2DEA,
    0x2DEB, 0x2DEC, 0x2DED, 0x2DEE, 0x2DEF, 0x2DF0, 0x2DF1, 0x2DF2, 0x2DF3, 0x2DF4, 0x2DF5, 0x2DF6, 0x2DF7, 0x2DF8,
    0x2DF9, 0x2DFA, 0x2DFB, 0x2DFC, 0x2DFD, 0x2DFE, 0x2DFF, 0xA66F, 0xA67C, 0xA67D, 0xA6F0, 0xA6F1, 0xA8E0, 0xA8E1,
    0xA8E2, 0xA8E3, 0xA8E4, 0xA8E5, 0xA8E6, 0xA8E7, 0xA8E8, 0xA8E9, 0xA8EA, 0xA8EB, 0xA8EC, 0xA8ED, 0xA8EE, 0xA8EF,
    0xA8F0, 0xA8F1, 0xAAB0, 0xAAB2, 0xAAB3, 0xAAB7, 0xAAB8, 0xAABE, 0xAABF, 0xAAC1, 0xFE20, 0xFE21, 0xFE22, 0xFE23,
    0xFE24, 0xFE25, 0xFE26, 0x10A0F, 0x10A38, 0x1D185, 0x1D186, 0x1D187, 0x1D188, 0x1D189, 0x1D1AA, 0x1D1AB, 0x1D1AC,
    0x1D1AD, 0x1D242, 0x1D243, 0x1D244,
};
static_assert(sizeof(kDiacritics) / sizeof(kDiacritics[0]) == 297);

int diacritic_value(char32_t cp) {
    const auto *e = std::end(kDiacritics);
    const auto *it = std::lower_bound(std::begin(kDiacritics), e, cp);
    return it != e && *it == cp ? static_cast<int>(it - std::begin(kDiacritics)) : -1;
}

// A colour as a placeholder reads it: 256-colour index, or 24 bits.
std::uint32_t color_number(const Color &c) {
    if (const auto i = c.as<IndexedColor>()) return i->index;
    if (const auto t = c.as<TrueColor>())
        return (static_cast<std::uint32_t>(t->rgb.r) << 16) | (static_cast<std::uint32_t>(t->rgb.g) << 8) | t->rgb.b;
    return 0;
}

PictureDraw::Layer layer_of(std::int32_t z) {
    if (z < INT32_MIN / 2) return PictureDraw::Layer::under_backgrounds;
    return z < 0 ? PictureDraw::Layer::under_text : PictureDraw::Layer::over_text;
}

} // namespace

std::vector<PictureDraw> Screen::picture_draws() const {
    std::vector<PictureDraw> out;
    const Graphics &g = graphics_;
    if (g.placements().empty()) return out;
    const int cw = std::max(cell_w_, 1), ch = std::max(cell_h_, 1);
    const std::int32_t rows = size_.rows, cols = size_.cols;
    struct Order { std::int32_t z; std::uint32_t id; std::uint64_t key; };
    std::vector<Order> order;

    // ── placeholders: U+10EEEE cells ──
    std::map<std::uint64_t, std::pair<std::int32_t, std::int32_t>> virtual_pos;   // placement key -> min (row, col), live rows
    if (g.has_virtual()) {
        std::map<std::pair<std::uint32_t, std::uint32_t>, const Placement *> cache;
        struct Prev { bool on{false}; Color fg, ul; int row{0}, col{0}, msb{0}; };
        for (std::int32_t v = 0; v < rows; ++v) {
            const auto cells = abs_row_cells(viewport_to_abs(v));
            if (cells.empty()) continue;
            Prev prev;
            // the run being merged: cells of one placement, one image row, consecutive columns
            const Placement *run_p = nullptr;
            int run_row = 0, run_col0 = 0, run_c0 = 0, run_n = 0;
            Graphics::Geometry run_g;
            const auto flush = [&] {
                if (run_p == nullptr || run_n == 0) { run_p = nullptr; return; }
                // the run's cells, in the box the image is fitted into
                const int bx0 = run_col0 * cw, bx1 = (run_col0 + run_n) * cw, by0 = run_row * ch, by1 = by0 + ch;
                const int ix0 = std::max(bx0, run_g.x), ix1 = std::min(bx1, run_g.x + run_g.w);
                const int iy0 = std::max(by0, run_g.y), iy1 = std::min(by1, run_g.y + run_g.h);
                if (ix1 > ix0 && iy1 > iy0 && run_g.w > 0 && run_g.h > 0) {
                    PictureDraw d;
                    d.image = run_p->image;
                    d.row = v;
                    d.col = run_c0;
                    d.x = ix0 - bx0;
                    d.y = iy0 - by0;
                    d.width = ix1 - ix0;
                    d.height = iy1 - iy0;
                    const float sx = run_g.sw / static_cast<float>(run_g.w), sy = run_g.sh / static_cast<float>(run_g.h);
                    d.src_x = run_g.sx + static_cast<float>(ix0 - run_g.x) * sx;
                    d.src_y = run_g.sy + static_cast<float>(iy0 - run_g.y) * sy;
                    d.src_w = static_cast<float>(ix1 - ix0) * sx;
                    d.src_h = static_cast<float>(iy1 - iy0) * sy;
                    d.z = run_p->z;
                    d.layer = layer_of(d.z);
                    out.push_back(d);
                    order.push_back({d.z, run_p->image_id, run_p->key});
                }
                run_p = nullptr;
                run_n = 0;
            };
            for (std::int32_t c = 0; c < cols && c < static_cast<std::int32_t>(cells.size()); ++c) {
                const Cell &cell = cells[static_cast<std::size_t>(c)];
                if (cell.cp != gfx::kPlaceholder) {
                    prev.on = false;
                    flush();
                    continue;
                }
                int d[3] = {0, 0, 0}, n = 0;
                for (char32_t m : marks_of(cell)) {
                    const int val = diacritic_value(m);
                    if (val < 0) break;
                    d[n++] = val;
                    if (n == 3) break;
                }
                const Color fg = cell.pen.fg, ul = cell.pen.underline_color;
                const bool same = prev.on && prev.fg == fg && prev.ul == ul;
                int row = d[0], col = d[1], msb = d[2];
                if (n == 0) {
                    if (same) { row = prev.row; col = prev.col + 1; msb = prev.msb; }
                } else if (n == 1) {
                    if (same && prev.row == row) { col = prev.col + 1; msb = prev.msb; }
                } else if (n == 2) {
                    if (same && prev.row == row && prev.col + 1 == col) msb = prev.msb;
                }
                prev = Prev{true, fg, ul, row, col, msb};
                const std::uint32_t id = (color_number(fg) & 0xFFFFFFu) | (static_cast<std::uint32_t>(msb & 0xFF) << 24);
                const std::uint32_t pid = color_number(ul);
                const Placement *vp = nullptr;
                if (id != 0) {
                    auto [it, fresh] = cache.try_emplace({id, pid}, nullptr);
                    if (fresh) it->second = g.virtual_placement(id, pid);
                    vp = it->second;
                }
                if (vp == nullptr) { flush(); continue; }
                const std::int32_t live = v - scroll_offset_;
                auto [pos, fresh] = virtual_pos.try_emplace(vp->key, std::pair{live, c});
                if (!fresh) pos->second = {std::min(pos->second.first, live), std::min(pos->second.second, c)};
                if (run_p == vp && run_row == row && run_col0 + run_n == col && run_c0 + run_n == c) {
                    ++run_n;
                    continue;
                }
                flush();
                const Graphics::Geometry geo = g.layout(*vp, cw, ch);
                if (geo.empty || row >= geo.rows || col >= geo.cols) continue;
                run_p = vp;
                run_g = geo;
                run_row = row;
                run_col0 = col;
                run_c0 = c;
                run_n = 1;
            }
            flush();
        }
    }

    // ── placements ──
    const Graphics::VirtualAt at_virtual = [&](const Placement &p) -> std::optional<std::pair<std::int32_t, std::int32_t>> {
        const auto it = virtual_pos.find(p.key);
        if (it == virtual_pos.end()) return std::nullopt;
        return it->second;
    };
    for (const auto &p : g.placements()) {
        if (p.is_virtual) continue;
        const auto at = g.anchor(p, at_virtual);
        if (!at) continue;
        const Graphics::Geometry geo = g.layout(p, cw, ch);
        if (geo.empty) continue;
        const std::int32_t vr = at->first + scroll_offset_;
        if (vr + geo.rows <= 0 || vr >= rows) continue;   // not in view
        PictureDraw d;
        d.image = p.image;
        d.row = vr;
        d.col = at->second;
        d.x = geo.x;
        d.y = geo.y;
        d.width = geo.w;
        d.height = geo.h;
        d.src_x = geo.sx;
        d.src_y = geo.sy;
        d.src_w = geo.sw;
        d.src_h = geo.sh;
        d.z = p.z;
        d.layer = layer_of(p.z);
        out.push_back(d);
        order.push_back({p.z, p.image_id, p.key});
    }

    // draw order: z, then the lower image id, then the older placement
    std::vector<std::size_t> idx(out.size());
    for (std::size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    std::ranges::stable_sort(idx, [&](std::size_t a, std::size_t b) {
        const Order &x = order[a], &y = order[b];
        if (x.z != y.z) return x.z < y.z;
        if (x.id != y.id) return x.id < y.id;
        return x.key < y.key;
    });
    std::vector<PictureDraw> sorted;
    sorted.reserve(out.size());
    for (std::size_t i : idx) sorted.push_back(out[i]);
    return sorted;
}

bool Screen::set_picture_colors(const std::array<Rgb, 256> &colors) {
    const bool a = graphics_.set_colors(colors);
    const bool b = alt_graphics_.set_colors(colors);
    if (a || b) touch();
    return a || b;
}

// XTSMGRAPHICS: CSI ? Pi ; Pa ; Pv S -- Pi 1 colour registers, 2 sixel
// geometry, 3 ReGIS (not here); Pa 1 read, 2 reset, 3 set, 4 read the most.
// Answer: CSI ? Pi ; Ps ; Pv S (Ps 0 done, 1 Pi unknown, 2 Pa unknown).
void Screen::xtsmgraphics(std::span<const int> p) {
    const int pi = p.empty() ? 0 : p[0];
    const int pa = p.size() > 1 ? p[1] : 0;
    const int pv = p.size() > 2 ? p[2] : 0;
    std::string r = "\x1b[?" + std::to_string(pi) + ';';
    const auto done = [&](std::initializer_list<int> vals) {
        r += '0';
        for (int v : vals) r += ';' + std::to_string(v);
        reply(r + 'S');
    };
    if (pi == 1) {
        switch (pa) {
        case 1: done({graphics_.sixel_registers()}); return;
        case 2:
            graphics_.set_sixel_registers(1024);
            alt_graphics_.set_sixel_registers(1024);
            done({graphics_.sixel_registers()});
            return;
        case 3:
            graphics_.set_sixel_registers(pv);
            alt_graphics_.set_sixel_registers(pv);
            done({graphics_.sixel_registers()});
            return;
        case 4: done({4096}); return;
        default: reply(r + "2;0S"); return;
        }
    }
    if (pi == 2) {
        const int w = std::max(cell_w_, 1) * size_.cols, h = std::max(cell_h_, 1) * size_.rows;
        switch (pa) {
        case 1: case 2: case 3: done({std::min(w, gfx::kMaxSide), std::min(h, gfx::kMaxSide)}); return;
        case 4: done({4096, 4096}); return;
        default: reply(r + "2;0S"); return;
        }
    }
    reply(r + "1;0S");
}

} // namespace toe::term
