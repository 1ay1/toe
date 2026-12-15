// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Placements going away: kitty's a=d in all its forms, the screen clearing,
// text scrolling (with margins: pictures inside them move and are clipped
// at their edges), and a reflow moving lines.

#include "graphics_internal.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace toe::term {

std::size_t Graphics::remove_placements(const std::function<bool(const Placement &)> &pred, bool free) {
    std::unordered_set<std::uint64_t> gone;
    for (const auto &p : placements_)
        if (pred(p)) gone.insert(p.key);
    if (gone.empty()) return 0;
    // every placement relative to one going goes too, down the chain
    const std::size_t direct = gone.size();
    for (bool grew = true; grew;) {
        grew = false;
        for (const auto &p : placements_)
            if (p.parent != 0 && gone.contains(p.parent) && gone.insert(p.key).second) grew = true;
    }
    std::unordered_set<std::uint64_t> touched, cascaded;
    for (const auto &p : placements_) {
        if (!gone.contains(p.key)) continue;
        touched.insert(p.image);
        if (pred(p)) continue;
        cascaded.insert(p.image);
    }
    std::erase_if(placements_, [&](const Placement &p) {
        if (!gone.contains(p.key)) return false;
        if (p.is_virtual) --virtual_count_;
        return true;
    });
    (void)direct;
    for (std::uint64_t k : touched) {
        if (std::ranges::any_of(placements_, [&](const Placement &p) { return p.image == k; })) continue;
        const Image *img = image_by_key(k);
        if (img == nullptr) continue;
        // freed when asked (upper case), when nothing could place it again
        // (no id), or when it went with its group (a relative placement's)
        if (free || img->id == 0 || cascaded.contains(k)) erase_image(k);
    }
    ++revision_;
    return gone.size();
}

void Graphics::do_delete(const Cmd &c, const GfxContext &ctx, bool &changed) {
    const char d = c.ch('d', 'a');
    const bool upper = std::isupper(static_cast<unsigned char>(d)) != 0;
    const char what = static_cast<char>(std::tolower(static_cast<unsigned char>(d)));
    const int cw = std::max(ctx.cell_w, 1), ch = std::max(ctx.cell_h, 1);
    // the cells a (non-virtual) placement covers
    const auto covers = [&](const Placement &p, std::int32_t row, std::int32_t col) {
        if (p.is_virtual) return false;
        const auto at = anchor(p);
        if (!at) return false;
        const Geometry g = layout(p, cw, ch);
        return row >= at->first && row < at->first + g.rows && col >= at->second && col < at->second + g.cols;
    };
    const auto in_rows = [&](const Placement &p, std::int32_t r0, std::int32_t r1) {   // [r0, r1)
        if (p.is_virtual) return false;
        const auto at = anchor(p);
        if (!at) return false;
        const Geometry g = layout(p, cw, ch);
        return at->first < r1 && at->first + g.rows > r0;
    };
    const std::uint32_t pid = c.u32('p');
    const auto x = static_cast<std::int32_t>(c.get('x')) - 1, y = static_cast<std::int32_t>(c.get('y')) - 1;
    std::size_t n = 0;
    switch (what) {
    case 'a':   // every placement on the screen
        n = remove_placements([&](const Placement &p) { return in_rows(p, 0, ctx.rows); }, upper);
        break;
    case 'i':
    case 'n': {
        Image *img = nullptr;
        if (what == 'i') img = find_id(c.u32('i'));
        else {
            Cmd byno;
            byno.v['I'] = c.get('I');
            byno.has['I'] = true;
            img = find(byno);
        }
        if (img == nullptr) break;
        const std::uint64_t k = img->key;
        n = remove_placements([&](const Placement &p) { return p.image == k && (pid == 0 || p.placement_id == pid); },
                              upper);
        if (upper && pid == 0 && image_by_key(k) != nullptr &&
            std::ranges::none_of(placements_, [&](const Placement &p) { return p.image == k; })) {
            erase_image(k);
            ++n;
        }
        break;
    }
    case 'c':
        n = remove_placements([&](const Placement &p) { return covers(p, ctx.cursor_row, ctx.cursor_col); }, upper);
        break;
    case 'p':
        n = remove_placements([&](const Placement &p) { return covers(p, y, x); }, upper);
        break;
    case 'q': {
        const auto z = static_cast<std::int32_t>(c.get('z'));
        n = remove_placements([&](const Placement &p) { return p.z == z && covers(p, y, x); }, upper);
        break;
    }
    case 'r': {
        const auto lo = static_cast<std::uint32_t>(c.get('x')), hi = static_cast<std::uint32_t>(c.get('y'));
        const auto in = [&](std::uint32_t id) { return id != 0 && id >= lo && id <= hi; };
        n = remove_placements([&](const Placement &p) { return in(p.image_id); }, upper);
        if (upper) {
            std::vector<std::uint64_t> drop;
            for (const auto &[k, img] : images_)
                if (in(img.id)) drop.push_back(k);
            for (auto k : drop) { erase_image(k); ++n; }
        }
        break;
    }
    case 'x':
        n = remove_placements([&](const Placement &p) {
            if (p.is_virtual) return false;
            const auto at = anchor(p);
            if (!at) return false;
            const Geometry g = layout(p, cw, ch);
            return x >= at->second && x < at->second + g.cols;
        }, upper);
        break;
    case 'y':
        n = remove_placements([&](const Placement &p) { return in_rows(p, y, y + 1); }, upper);
        break;
    case 'z': {
        const auto z = static_cast<std::int32_t>(c.get('z'));
        n = remove_placements([&](const Placement &p) { return !p.is_virtual && p.z == z; }, upper);
        break;
    }
    case 'f': {   // an image's animation frames: back to the root alone
        Image *img = find(c);
        if (img == nullptr || img->frames.empty()) break;
        img->rgba = std::move(img->frames.front().rgba);
        img->root_gap_ms = img->frames.front().gap_ms;
        img->frames.clear();
        img->current = 0;
        img->anim = Image::Anim::stopped;
        img->loops_done = 0;
        img->next_advance_ms = 0;
        img->version = ++pixels_seq_;
        account();
        ++n;
        break;
    }
    default: break;
    }
    if (n > 0) changed = true;
}

bool Graphics::clear_screen(int cell_w, int cell_h) {
    if (placements_.empty()) return false;
    const int cw = std::max(cell_w, 1), ch = std::max(cell_h, 1);
    return remove_placements([&](const Placement &p) {
        return !p.is_virtual && p.parent == 0 && p.row + layout(p, cw, ch).rows > 0;
    }, false) > 0;
}

bool Graphics::clear_history(int cell_w, int cell_h) {
    if (placements_.empty()) return false;
    const int cw = std::max(cell_w, 1), ch = std::max(cell_h, 1);
    return remove_placements([&](const Placement &p) {
        return !p.is_virtual && p.parent == 0 && p.row + layout(p, cw, ch).rows <= 0;
    }, false) > 0;
}

void Graphics::scroll(std::int32_t amount, std::int32_t top, std::int32_t bottom, bool margins, std::int32_t limit,
                      int cell_w, int cell_h) {
    if (placements_.empty() || amount == 0) return;
    const int cw = std::max(cell_w, 1), ch = std::max(cell_h, 1);
    std::unordered_set<std::uint64_t> drop;
    for (auto &p : placements_) {
        if (p.is_virtual || p.parent != 0) continue;
        const Geometry g = layout(p, cw, ch);
        if (!margins) {
            p.row += amount;
            if (p.row + g.rows <= limit) drop.insert(p.key);
            continue;
        }
        if (p.row < top || p.row + g.rows - 1 > bottom) continue;   // only pictures wholly inside the region move
        p.row += amount;
        if (p.row + g.rows - 1 < top || p.row > bottom) { drop.insert(p.key); continue; }
        // clipped at the region's edge: freeze its size, cut the source
        const auto clip = [&](int cut_px, bool from_top) {
            if (g.empty || cut_px >= g.h) { drop.insert(p.key); return; }
            const float s = g.sh / static_cast<float>(g.h);
            const float scut = static_cast<float>(cut_px) * s;
            p.src_x = static_cast<int>(g.sx);
            p.src_w = std::max(1, static_cast<int>(g.sw + 0.5f));
            p.src_y = static_cast<int>(g.sy + (from_top ? scut : 0.0f) + 0.5f);
            p.src_h = std::max(1, static_cast<int>(g.sh - scut + 0.5f));
            p.dst_w = g.w;
            p.dst_h = g.h - cut_px;
            p.x_off = g.x;
            p.cols = 0;
            p.rows = 0;
        };
        if (p.row < top) {
            const int n = top - p.row;
            const int cut = n * ch - g.y;
            clip(std::max(cut, 0), true);
            p.y_off = std::max(0, g.y - n * ch);
            p.row = top;
        } else if (p.row + g.rows - 1 > bottom) {
            const int n = p.row + g.rows - 1 - bottom;
            const int keep = (g.rows - n) * ch;   // px of the cells left
            const int cut = g.y + g.h - keep;
            clip(std::max(cut, 0), false);
            p.y_off = g.y;
        }
    }
    if (!drop.empty()) remove_placements([&](const Placement &p) { return drop.contains(p.key); }, false);
    ++revision_;
}

void Graphics::remap_rows(const std::function<std::optional<std::int32_t>(std::int32_t)> &where) {
    if (placements_.empty()) return;
    std::unordered_set<std::uint64_t> drop;
    for (auto &p : placements_) {
        if (p.is_virtual || p.parent != 0) continue;
        if (const auto r = where(p.row)) p.row = *r;
        else drop.insert(p.key);
    }
    if (!drop.empty()) remove_placements([&](const Placement &p) { return drop.contains(p.key); }, false);
    ++revision_;
}

} // namespace toe::term
