// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Where a placement's pixels land: the source rect, the cells it spans
// (c= and r=, one of them derived from the aspect, or both with the
// picture letterboxed inside), the X/Y offset, and relative placements.

#include "graphics_internal.hpp"

#include <algorithm>
#include <cmath>

namespace toe::term {

Graphics::Geometry Graphics::layout(const Placement &p, int cell_w, int cell_h) const {
    Geometry g;
    const int cw = std::max(cell_w, 1), ch = std::max(cell_h, 1);
    const Image *img = image_by_key(p.image);
    g.cols = std::max(p.cols, 1);
    g.rows = std::max(p.rows, 1);
    if (img == nullptr || img->width <= 0 || img->height <= 0) return g;
    const int W = img->width, H = img->height;
    const int sx = std::clamp(p.src_x, 0, W), sy = std::clamp(p.src_y, 0, H);
    const int sw = p.src_w > 0 ? std::min(p.src_w, W - sx) : W - sx;
    const int sh = p.src_h > 0 ? std::min(p.src_h, H - sy) : H - sy;
    if (sw <= 0 || sh <= 0) return g;
    g.sx = static_cast<float>(sx);
    g.sy = static_cast<float>(sy);
    g.sw = static_cast<float>(sw);
    g.sh = static_cast<float>(sh);
    const int x0 = std::max(p.x_off, 0), y0 = std::max(p.y_off, 0);
    const auto up = [](int px, int cell) { return std::max(1, (px + cell - 1) / cell); };
    g.x = x0;
    g.y = y0;
    if (p.dst_w > 0 && p.dst_h > 0) {   // frozen (clipped by a margin)
        g.w = p.dst_w;
        g.h = p.dst_h;
        g.cols = up(x0 + g.w, cw);
        g.rows = up(y0 + g.h, ch);
    } else if (p.cols > 0 && p.rows > 0) {
        const int bw = std::max(p.cols * cw - x0, 1), bh = std::max(p.rows * ch - y0, 1);
        if (p.stretch) {
            g.w = bw;
            g.h = bh;
        } else {   // letterboxed: the aspect kept, centred in the box
            const double s = std::min(static_cast<double>(bw) / sw, static_cast<double>(bh) / sh);
            g.w = std::clamp(static_cast<int>(std::lround(sw * s)), 1, bw);
            g.h = std::clamp(static_cast<int>(std::lround(sh * s)), 1, bh);
            g.x = x0 + (bw - g.w) / 2;
            g.y = y0 + (bh - g.h) / 2;
        }
        g.cols = p.cols;
        g.rows = p.rows;
    } else if (p.cols > 0) {
        g.w = std::max(p.cols * cw - x0, 1);
        g.h = std::max(1, static_cast<int>(std::lround(static_cast<double>(sh) * g.w / sw)));
        g.cols = p.cols;
        g.rows = up(y0 + g.h, ch);
    } else if (p.rows > 0) {
        g.h = std::max(p.rows * ch - y0, 1);
        g.w = std::max(1, static_cast<int>(std::lround(static_cast<double>(sw) * g.h / sh)));
        g.rows = p.rows;
        g.cols = up(x0 + g.w, cw);
    } else {   // its own size
        g.w = sw;
        g.h = sh;
        g.cols = up(x0 + sw, cw);
        g.rows = up(y0 + sh, ch);
    }
    g.empty = false;
    return g;
}

std::optional<std::pair<std::int32_t, std::int32_t>> Graphics::anchor(const Placement &p, const VirtualAt &virtual_at) const {
    const Placement *cur = &p;
    std::int32_t dr = 0, dc = 0;
    for (int depth = 0; cur->parent != 0; ++depth) {
        if (depth > gfx::kMaxChain + 1) return std::nullopt;
        dr += cur->off_v;
        dc += cur->off_h;
        const Placement *up = nullptr;
        for (const auto &e : placements_)
            if (e.key == cur->parent) { up = &e; break; }
        if (up == nullptr) return std::nullopt;
        if (up->is_virtual) {
            if (!virtual_at) return std::nullopt;
            const auto v = virtual_at(*up);
            if (!v) return std::nullopt;
            return std::pair{v->first + dr, v->second + dc};
        }
        cur = up;
    }
    if (cur->is_virtual) return std::nullopt;
    return std::pair{cur->row + dr, cur->col + dc};
}

const Placement *Graphics::virtual_placement(std::uint32_t image_id, std::uint32_t placement_id) const {
    const Image *img = image(image_id);
    if (img == nullptr) return nullptr;
    const Placement *any = nullptr;
    for (const auto &p : placements_) {
        if (!p.is_virtual || p.image != img->key) continue;
        if (placement_id == 0) {
            if (any == nullptr || p.key > any->key) any = &p;   // the newest
        } else if (p.placement_id == placement_id) {
            return &p;
        }
    }
    return any;
}

} // namespace toe::term
