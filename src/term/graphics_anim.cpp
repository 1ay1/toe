// SPDX-License-Identifier: LGPL-2.0-or-later
//
// kitty animation: loading frames (a=f), controlling the animation (a=a),
// composing frames (a=c), and the terminal-driven clock.

#include "graphics_internal.hpp"

#include <algorithm>
#include <cstring>

namespace toe::term {

namespace {

// The pixels of frame `i` (0-based): a still image's only frame is its rgba.
std::vector<std::uint8_t> &pixels(Image &img, int i) {
    return img.frames.empty() ? img.rgba : img.frames[static_cast<std::size_t>(i)].rgba;
}

// Make the frame list real (a still image becomes frame 1 of an animation).
void materialize(Image &img) {
    if (!img.frames.empty()) return;
    img.frames.push_back(Image::Frame{img.rgba, img.root_gap_ms});
}

int gap_of(const Image &img, int i) {
    return img.frames.empty() ? img.root_gap_ms : img.frames[static_cast<std::size_t>(i)].gap_ms;
}

} // namespace

void Graphics::show_frame(Image &img, int index) {
    img.current = index;
    if (!img.frames.empty()) img.rgba = img.frames[static_cast<std::size_t>(index)].rgba;
    img.version = ++pixels_seq_;
    ++revision_;
}

void Graphics::frame(const Cmd &c, std::vector<std::uint8_t> &&data, Outcome &out, bool &changed) {
    Image *img = find(c);
    if (img == nullptr) {
        out.error = "ENOENT:Animation frame data for a non-existent image";
        return;
    }
    out.id = img->id;
    if (img->indexed != 0) {
        out.error = "EINVAL:Indexed images cannot be animated";
        return;
    }
    const int W = img->width, H = img->height;
    // the data covers s x v at (x, y); by default the whole image
    Cmd cc = c;
    if (!cc.given('s') || cc.get('s') == 0) { cc.v['s'] = W; cc.has['s'] = true; }
    if (!cc.given('v') || cc.get('v') == 0) { cc.v['v'] = H; cc.has['v'] = true; }
    int w = 0, h = 0;
    std::vector<std::uint8_t> px;
    out.error = load(cc, std::move(data), w, h, px, nullptr);
    if (!out.error.empty()) return;
    const int x = c.i32('x'), y = c.i32('y');
    if (x < 0 || y < 0 || x + w > W || y + h > H) {
        out.error = "EINVAL:The frame data is out of the image's bounds";
        return;
    }
    const bool overwrite = c.get('X') == 1;
    const int edit = c.i32('r'), base = c.i32('c');
    const int z = c.i32('z');
    const std::size_t frame_bytes = static_cast<std::size_t>(W) * static_cast<std::size_t>(H) * 4;
    if (edit > 0) {   // draw onto an existing frame
        if (edit > img->frame_count()) {
            out.error = "ENOENT:No such frame";
            return;
        }
        auto &canvas = pixels(*img, edit - 1);
        gfx::blit(canvas, W, px.data(), w, h, w * 4, x, y, overwrite);
        if (z != 0) {
            if (img->frames.empty()) img->root_gap_ms = z > 0 ? z : 0;
            else img->frames[static_cast<std::size_t>(edit - 1)].gap_ms = z > 0 ? z : 0;
        }
        if (edit - 1 == img->current) show_frame(*img, img->current);
        changed = true;
        ++revision_;
        return;
    }
    if (base > img->frame_count()) {
        out.error = "ENOENT:No such base frame";
        return;
    }
    std::vector<std::uint8_t> canvas;
    if (base > 0) {
        canvas = pixels(*img, base - 1);
    } else {   // a background colour, RGBA in 32 bits
        const auto bg = static_cast<std::uint32_t>(c.get('Y'));
        canvas.resize(frame_bytes);
        const std::uint8_t col[4] = {static_cast<std::uint8_t>(bg >> 24), static_cast<std::uint8_t>(bg >> 16),
                                     static_cast<std::uint8_t>(bg >> 8), static_cast<std::uint8_t>(bg)};
        for (std::size_t i = 0; i < frame_bytes; i += 4) std::memcpy(canvas.data() + i, col, 4);
    }
    gfx::blit(canvas, W, px.data(), w, h, w * 4, x, y, overwrite);
    if (used_ + frame_bytes > quota_) {
        evict(used_ + frame_bytes - quota_, img->key);
        if (used_ + frame_bytes > quota_) {
            out.error = "ENOSPC:No space for the frame";
            return;
        }
    }
    const std::uint64_t key = img->key;
    img = const_cast<Image *>(image_by_key(key));
    if (img == nullptr) return;
    materialize(*img);
    const bool waiting = img->anim == Image::Anim::loading && img->current == img->frame_count() - 1;
    img->frames.push_back(Image::Frame{std::move(canvas), z > 0 ? z : z < 0 ? 0 : 40});
    account();
    if (waiting) img->next_advance_ms = 0;   // loading: it was holding the last frame for this one
    changed = true;
    ++revision_;
}

void Graphics::animate(const Cmd &c, Outcome &out, bool &changed) {
    Image *img = find(c);
    if (img == nullptr) {
        out.error = "ENOENT:Animation control for a non-existent image";
        return;
    }
    out.id = img->id;
    if (c.given('r') && c.given('z') && c.get('z') != 0) {   // a frame's gap
        const int r = c.i32('r');
        if (r < 1 || r > img->frame_count()) {
            out.error = "ENOENT:No such frame";
            return;
        }
        const int gap = c.get('z') > 0 ? c.i32('z') : 0;
        if (img->frames.empty()) img->root_gap_ms = gap;
        else img->frames[static_cast<std::size_t>(r - 1)].gap_ms = gap;
    }
    if (c.given('c') && c.get('c') > 0) {   // a frame made current
        const int f = c.i32('c');
        if (f > img->frame_count()) {
            out.error = "ENOENT:No such frame";
            return;
        }
        show_frame(*img, f - 1);
        img->next_advance_ms = 0;
        changed = true;
    }
    if (c.given('v') && c.get('v') > 0) img->max_loops = c.get('v') == 1 ? 0 : c.i32('v') - 1;
    if (c.given('s')) {
        const auto s = c.get('s');
        const auto was = img->anim;
        if (s == 1) {
            img->anim = Image::Anim::stopped;
            img->loops_done = 0;
        } else if (s == 2 || s == 3) {
            img->anim = s == 2 ? Image::Anim::loading : Image::Anim::running;
            if (was == Image::Anim::stopped) img->next_advance_ms = 0;
        }
    }
    ++revision_;
}

void Graphics::compose(const Cmd &c, Outcome &out, bool &changed) {
    Image *img = find(c);
    if (img == nullptr) {
        out.error = "ENOENT:Composition for a non-existent image";
        return;
    }
    out.id = img->id;
    if (img->indexed != 0) {
        out.error = "EINVAL:Indexed images cannot be composed";
        return;
    }
    const int src = c.i32('r'), dst = c.i32('c');
    if (src < 1 || dst < 1 || src > img->frame_count() || dst > img->frame_count()) {
        out.error = "ENOENT:No such frame";
        return;
    }
    const int W = img->width, H = img->height;
    const int w = c.given('w') && c.get('w') > 0 ? c.i32('w') : W;
    const int h = c.given('h') && c.get('h') > 0 ? c.i32('h') : H;
    const int sx = c.i32('X'), sy = c.i32('Y'), dx = c.i32('x'), dy = c.i32('y');
    if (sx < 0 || sy < 0 || dx < 0 || dy < 0 || sx + w > W || sy + h > H || dx + w > W || dy + h > H) {
        out.error = "EINVAL:The rectangle is out of the image's bounds";
        return;
    }
    if (src == dst && sx < dx + w && dx < sx + w && sy < dy + h && dy < sy + h) {
        out.error = "EINVAL:The source and destination overlap in the same frame";
        return;
    }
    const std::vector<std::uint8_t> from = pixels(*img, src - 1);   // a copy: src may be dst
    auto &to = pixels(*img, dst - 1);
    gfx::blit(to, W, from.data() + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(W) + static_cast<std::size_t>(sx)) * 4,
              w, h, W * 4, dx, dy, c.get('C') == 1);
    if (dst - 1 == img->current) {
        show_frame(*img, img->current);
        changed = true;
    }
    ++revision_;
}

bool Graphics::advance_animations(std::uint64_t now_ms) {
    bool any = false;
    for (auto &[k, img] : images_) {
        const int n = img.frame_count();
        if (n < 2 || img.anim == Image::Anim::stopped) continue;
        if (img.next_advance_ms == 0) {   // the first tick starts the clock
            if (img.anim == Image::Anim::loading && img.current == n - 1) continue;
            const int g = gap_of(img, img.current);
            img.next_advance_ms = now_ms + static_cast<std::uint64_t>(std::max(g, 0));
            if (g > 0) continue;
        }
        if (now_ms < img.next_advance_ms) continue;
        int cur = img.current;
        bool moved = false, stop = false;
        // step to the next frame that is shown (gapless ones are skipped)
        for (int guard = 0; guard < 2 * n + 2; ++guard) {
            int nxt = cur + 1;
            if (nxt >= n) {
                if (img.anim == Image::Anim::loading) { stop = true; break; }   // wait for more frames
                ++img.loops_done;
                if (img.max_loops > 0 && img.loops_done >= img.max_loops) {
                    img.anim = Image::Anim::stopped;
                    img.loops_done = 0;
                    stop = true;
                    break;
                }
                nxt = 0;
            }
            cur = nxt;
            moved = true;
            if (gap_of(img, cur) > 0) break;
        }
        if (moved && cur != img.current) {
            show_frame(img, cur);
            any = true;
        }
        if (stop) {
            img.next_advance_ms = 0;
            continue;
        }
        const auto gap = static_cast<std::uint64_t>(std::max(gap_of(img, img.current), 1));
        // from the deadline just passed, not from now (a late tick must not
        // stretch the loop); after a long stall, from now
        img.next_advance_ms += gap;
        if (img.next_advance_ms <= now_ms) img.next_advance_ms = now_ms + gap;
    }
    return any;
}

std::uint64_t Graphics::next_animation_deadline() const noexcept {
    std::uint64_t soonest = 0;
    for (const auto &[k, img] : images_) {
        const int n = img.frame_count();
        if (n < 2 || img.anim == Image::Anim::stopped) continue;
        if (img.anim == Image::Anim::loading && img.current == n - 1) continue;   // waiting for frames
        if (img.next_advance_ms == 0) return 1;   // unseeded: due now (1, as 0 reads "idle")
        if (soonest == 0 || img.next_advance_ms < soonest) soonest = img.next_advance_ms;
    }
    return soonest;
}

bool Graphics::has_animations() const noexcept {
    return std::ranges::any_of(images_, [](const auto &e) {
        return e.second.frame_count() > 1 && e.second.anim != Image::Anim::stopped;
    });
}

} // namespace toe::term
