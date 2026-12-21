// SPDX-License-Identifier: MIT
//
// The kitty graphics protocol: parsing a command, chunked transmission,
// storing images (ids, numbers, quota), putting placements, replies and
// feature queries. Deleting and scrolling live in graphics_delete.cpp,
// animation in graphics_anim.cpp, reading the pixels in graphics_media.cpp,
// layout in graphics_layout.cpp, sixel in sixel.cpp.

#include "graphics_internal.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>

namespace toe::term {

std::size_t Image::bytes() const noexcept {
    std::size_t n = rgba.size() + indices.size();
    for (const auto &f : frames) n += f.rgba.size();
    return n;
}

const Image *Graphics::image(std::uint32_t id) const noexcept {
    if (id == 0) return nullptr;
    for (const auto &[k, img] : images_)
        if (img.id == id) return &img;
    return nullptr;
}

void Graphics::clear() {
    images_.clear();
    placements_.clear();
    loading_ = {};
    used_ = 0;
    virtual_count_ = 0;
    iterm_multipart_ = false;
    iterm_args_.clear();
    iterm_b64_.clear();
    ++revision_;
}

// ── parsing ──

bool Graphics::parse(std::string_view control, Cmd &out) {
    std::size_t i = 0;
    bool ok = true;
    while (i <= control.size()) {
        std::size_t comma = control.find(',', i);
        if (comma == std::string_view::npos) comma = control.size();
        const std::string_view kv = control.substr(i, comma - i);
        i = comma + 1;
        if (kv.empty()) continue;   // a stray comma: ignored
        if (kv.size() < 2 || kv[1] != '=') { ok = false; continue; }
        const auto k = static_cast<unsigned char>(kv[0]);
        if (k >= 128) { ok = false; continue; }
        const std::string_view v = kv.substr(2);
        if (k == 'a' || k == 't' || k == 'o' || k == 'd' || k == 'e') {
            if (v.size() != 1) { ok = false; continue; }
            out.v[k] = static_cast<unsigned char>(v[0]);
        } else {
            std::int64_t n = 0;
            const auto r = std::from_chars(v.data(), v.data() + v.size(), n);
            if (v.empty() || r.ec != std::errc{} || r.ptr != v.data() + v.size() || n > 0xFFFFFFFFll ||
                n < -0x80000000ll) {
                ok = false;
                continue;
            }
            out.v[k] = n;
        }
        out.has[k] = true;
    }
    return ok;
}

// ── replies ──

void Graphics::respond(const Cmd &c, const Outcome &o, std::string *reply) const {
    if (reply == nullptr || !o.reply) return;
    const std::uint32_t id = o.id != 0 ? o.id : c.u32('i');
    const std::uint32_t number = c.u32('I');
    if (id == 0 && number == 0) return;   // the client named nothing: nobody to answer
    const auto q = c.get('q');
    if (o.error.empty() ? q >= 1 : q >= 2) return;
    std::string r = "\x1b_G";
    bool first = true;
    const auto key = [&](const char *k, std::uint32_t v) {
        if (!first) r += ',';
        first = false;
        r += k;
        r += '=';
        r += std::to_string(v);
    };
    if (id != 0) key("i", id);
    if (number != 0) key("I", number);
    const std::uint32_t pid = o.placement != 0 ? o.placement : c.u32('p');
    if (pid != 0) key("p", pid);
    r += ';';
    r += o.error.empty() ? std::string{"OK"} : o.error;
    r += "\x1b\\";
    *reply += r;
}

// e=: report each key of the query that this terminal supports, for that
// action, with the value asked about.
std::string Graphics::feature_query(const Cmd &c) const {
    const char act = c.ch('e', 0);
    const std::string_view actions = "tTqpdfac";
    std::string r = "\x1b_Gi=" + std::to_string(c.u32('i'));
    if (act == 0 || actions.find(act) == std::string_view::npos) return r + ";OK\x1b\\";
    r += ",e=";
    r += act;
    const auto transmit_key = [&](char k, std::int64_t v) {
        switch (k) {
        case 'f': return v == 8 || v == 16 || v == 24 || v == 32 || (v == 100 && static_cast<bool>(gfx::png_decoder()));
        case 't': return v == 'd' || ((v == 'f' || v == 't' || v == 's') && gfx::media_allowed());
        case 's': case 'v': case 'S': case 'O': return v >= 0;
        case 'o': return v == 'z' && static_cast<bool>(gfx::zlib_inflater());
        case 'N': return (v & ~std::int64_t{1}) == 0;
        default: return false;
        }
    };
    const auto display_key = [&](char k, std::int64_t v) {
        switch (k) {
        case 'x': case 'y': case 'w': case 'h': case 'X': case 'Y': case 'c': case 'r': case 'P': case 'Q': case 'p':
            return v >= 0;
        case 'C': case 'U': return v == 0 || v == 1;
        case 'z': case 'H': case 'V': return true;
        default: return false;
        }
    };
    const auto supported = [&](char k, std::int64_t v) -> bool {
        switch (act) {
        case 't': case 'q': return transmit_key(k, v);
        case 'T': return transmit_key(k, v) || display_key(k, v);
        case 'p': return display_key(k, v);
        case 'd':
            if (k == 'd') return std::string_view{"aAiInNcCfFpPqQrRxXyYzZ"}.find(static_cast<char>(v)) != std::string_view::npos;
            return k == 'p' || k == 'x' || k == 'y' || k == 'z';
        case 'f':
            if (k == 'f') return v == 24 || v == 32 || (v == 100 && static_cast<bool>(gfx::png_decoder()));
            if (k == 'X') return v == 0 || v == 1;
            if (k == 'x' || k == 'y' || k == 'c' || k == 'r') return v >= 0;
            if (k == 'Y' || k == 'z') return true;
            return transmit_key(k, v);
        case 'a':
            if (k == 's') return v >= 1 && v <= 3;
            return (k == 'r' || k == 'c' || k == 'v') ? v >= 0 : k == 'z';
        case 'c':
            if (k == 'C') return v == 0 || v == 1;
            return (k == 'r' || k == 'c' || k == 'x' || k == 'y' || k == 'w' || k == 'h' || k == 'X' || k == 'Y') && v >= 0;
        default: return false;
        }
    };
    const auto is_default = [&](char k, std::int64_t v) {
        if (k == 'f') return v == 32;
        if (k == 't') return v == 'd';
        if (k == 'd') return v == 'a';
        return v == 0;
    };
    for (int k = 0; k < 128; ++k) {
        const char ch = static_cast<char>(k);
        if (!c.has[static_cast<std::size_t>(k)] || ch == 'a' || ch == 'i' || ch == 'I' || ch == 'm' || ch == 'q' || ch == 'e')
            continue;
        const std::int64_t v = c.v[static_cast<std::size_t>(k)];
        if (is_default(ch, v) || !supported(ch, v)) continue;
        r += ',';
        r += ch;
        r += '=';
        if (ch == 't' || ch == 'o' || ch == 'd') r += static_cast<char>(v);
        else r += std::to_string(v);
    }
    return r + ";OK\x1b\\";
}

// ── the command ──

bool Graphics::handle_apc(std::string_view data, const GfxContext &ctx, std::string *reply) {
    if (data.empty() || data.front() != 'G') return false;
    data.remove_prefix(1);
    std::string_view control = data, payload;
    if (const auto semi = data.find(';'); semi != std::string_view::npos) {
        control = data.substr(0, semi);
        payload = data.substr(semi + 1);
    }
    last_placed_.reset();
    Cmd c;
    const bool parsed = parse(control, c);
    const char a = c.ch('a', 't');
    bool changed = false;
    const std::uint64_t rev0 = revision_;

    // A chunk of the transmission in flight: only m= (and q=) -- and a=f for
    // frames -- may come with it. Anything else ends the upload.
    if (loading_.active) {
        const char la = loading_.cmd.ch('a', 't');
        const bool cont = la == 'f' ? a == 'f' : (!c.given('a') || a == la);
        if (cont && parsed) {
            if (c.given('q')) {
                loading_.cmd.v['q'] = c.get('q');
                loading_.cmd.has['q'] = true;
            }
            if (loading_.error.empty()) {
                gfx::b64_feed(payload, loading_.bytes, loading_.b64_buf, loading_.b64_bits);
                if (loading_.bytes.size() > quota_) {
                    loading_.error = "EFBIG:Image data too large";
                    loading_.bytes = {};
                }
            }
            if (c.get('m') != 0) return false;
            Loading done = std::move(loading_);
            loading_ = {};
            Outcome out;
            if (!done.error.empty()) {
                out.error = done.error;
                respond(done.cmd, out, reply);
                return false;
            }
            const char da = done.cmd.ch('a', 't');
            if (da == 'q') {
                int w = 0, h = 0;
                std::vector<std::uint8_t> px, idx;
                out.error = load(done.cmd, std::move(done.bytes), w, h, px, &idx);
            } else if (da == 'f') {
                frame(done.cmd, std::move(done.bytes), out, changed);
            } else {
                transmit(done.cmd, std::move(done.bytes), ctx, out, changed);
            }
            respond(done.cmd, out, reply);
            if (revision_ != rev0) changed = true;
            return changed;
        }
        loading_ = {};   // abandoned: a new command (a delete above all) ends it
    }

    Outcome out;
    if (!parsed) {
        out.error = "EINVAL:Malformed graphics control block";
        respond(c, out, reply);
        return false;
    }
    if (c.given('i') && c.given('I') && c.get('i') != 0 && c.get('I') != 0) {
        out.error = "EINVAL:Must not specify both i and I";
        respond(c, out, reply);
        return false;
    }
    switch (a) {
    case 'q':
        if (c.given('e')) {
            if (reply != nullptr && c.u32('i') != 0 && c.get('q') < 1) *reply += feature_query(c);
            return false;
        }
        [[fallthrough]];
    case 't':
    case 'T':
    case 'f': {
        std::vector<std::uint8_t> bytes;
        std::uint32_t buf = 0;
        int bits = 0;
        gfx::b64_feed(payload, bytes, buf, bits);
        if (c.get('m') != 0) {   // the first of several chunks
            loading_.active = true;
            loading_.cmd = c;
            loading_.bytes = std::move(bytes);
            loading_.b64_buf = buf;
            loading_.b64_bits = bits;
            if (loading_.bytes.size() > quota_) loading_.error = "EFBIG:Image data too large";
            return false;
        }
        if (a == 'q') {
            int w = 0, h = 0;
            std::vector<std::uint8_t> px, idx;
            out.error = load(c, std::move(bytes), w, h, px, &idx);
        } else if (a == 'f') {
            frame(c, std::move(bytes), out, changed);
        } else {
            transmit(c, std::move(bytes), ctx, out, changed);
        }
        break;
    }
    case 'p': {
        Image *img = find(c);
        if (img == nullptr) {
            out.error = "ENOENT:Put command refers to a non-existent image";
            break;
        }
        out.id = img->id;
        put(c, *img, ctx, out, changed);
        break;
    }
    case 'd':
        do_delete(c, ctx, changed);
        out.reply = false;   // deletes are not answered
        break;
    case 'a': animate(c, out, changed); break;
    case 'c': compose(c, out, changed); break;
    default: out.error = "EINVAL:Unknown action"; break;
    }
    respond(c, out, reply);
    if (changed) ++revision_;
    return changed || revision_ != rev0;
}

// ── transmission ──

void Graphics::transmit(const Cmd &c, std::vector<std::uint8_t> &&data, const GfxContext &ctx, Outcome &out, bool &changed) {
    Image img;
    std::vector<std::uint8_t> idx;
    out.error = load(c, std::move(data), img.width, img.height, img.rgba, &idx);
    if (!out.error.empty()) return;
    const int f = c.i32('f', 32);
    if (f == 8 || f == 16) {
        img.indexed = static_cast<std::uint8_t>(f);
        img.indices = std::move(idx);
        repaint_indexed(img);
    }
    img.transient = (c.get('N') & 1) != 0;
    img.number = c.u32('I');
    if (c.u32('i') != 0) img.id = c.u32('i');
    else if (img.number != 0) img.id = fresh_id();
    out.id = img.id;
    const bool display = c.ch('a', 't') == 'T';
    if (img.id == 0 && !display) return;   // nothing could ever show it
    // Retransmitting an id replaces the image: the old one and every
    // placement of it go (shown again only when placed again).
    if (img.id != 0) {
        if (Image *old = find_id(img.id)) {
            const std::uint64_t k = old->key;
            remove_placements([&](const Placement &p) { return p.image == k; }, false);
            erase_image(k);
        }
    }
    Image &stored = store(std::move(img));
    changed = true;
    if (display) put(c, stored, ctx, out, changed);
}

std::uint32_t Graphics::fresh_id() {
    for (;;) {
        const std::uint32_t id = next_id_++;
        if (next_id_ == 0) next_id_ = 1u << 31;
        if (id != 0 && find_id(id) == nullptr) return id;
    }
}

Image *Graphics::find_id(std::uint32_t id) {
    if (id == 0) return nullptr;
    for (auto &[k, img] : images_)
        if (img.id == id) return &img;
    return nullptr;
}

Image *Graphics::find(const Cmd &c) {
    if (c.u32('i') != 0) return find_id(c.u32('i'));
    const std::uint32_t n = c.u32('I');
    if (n == 0) return nullptr;
    Image *best = nullptr;
    for (auto &[k, img] : images_)
        if (img.number == n && (best == nullptr || img.created > best->created)) best = &img;
    return best;
}

Image &Graphics::store(Image &&img) {
    img.key = next_key_++;
    img.created = img.key;
    img.version = ++pixels_seq_;
    const std::size_t need = img.bytes();
    if (used_ + need > quota_) evict(used_ + need - quota_, 0);
    const std::uint64_t k = img.key;
    auto &slot = images_[k];
    slot = std::move(img);
    used_ += need;
    ++revision_;
    return slot;
}

void Graphics::erase_image(std::uint64_t key) {
    auto it = images_.find(key);
    if (it == images_.end()) return;
    const std::size_t b = it->second.bytes();
    used_ = used_ > b ? used_ - b : 0;
    images_.erase(it);
    ++revision_;
}

void Graphics::account() {
    used_ = 0;
    for (const auto &[k, img] : images_) used_ += img.bytes();
}

// Over the quota: images no placement shows go first (transient ones before
// the rest, oldest first), then the oldest shown ones.
void Graphics::evict(std::size_t need, std::uint64_t keep) {
    std::vector<std::pair<int, std::uint64_t>> order;   // (rank, created) -> key via lookup
    std::vector<std::uint64_t> keys;
    for (const auto &[k, img] : images_) {
        if (k == keep) continue;
        const bool placed = std::ranges::any_of(placements_, [&](const Placement &p) { return p.image == k; });
        keys.push_back(k);
        order.emplace_back(placed ? 2 : img.transient ? 0 : 1, img.created);
    }
    std::vector<std::size_t> idx(keys.size());
    for (std::size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    std::ranges::sort(idx, [&](std::size_t a, std::size_t b) { return order[a] < order[b]; });
    std::size_t freed = 0;
    for (std::size_t i : idx) {
        if (freed >= need) break;
        const std::uint64_t k = keys[i];
        auto it = images_.find(k);
        if (it == images_.end()) continue;
        freed += it->second.bytes();
        remove_placements([&](const Placement &p) { return p.image == k; }, false);
        erase_image(k);
    }
}

// ── placing ──

bool Graphics::adopt(std::uint32_t id, bool anonymous, std::uint32_t number, bool transient, std::vector<Placement> placements) {
    Image *img = find_id(id);
    if (img == nullptr) return false;
    if (anonymous) img->id = 0;
    img->number = number;
    img->transient = transient;
    for (Placement &p : placements) {
        p.image = img->key;
        p.image_id = img->id;
        p.parent = 0;   // (a relative placement comes back where it was, on its own)
        (void)place(std::move(p));
    }
    ++revision_;
    return true;
}

std::uint64_t Graphics::place(Placement &&pl) {
    if (pl.placement_id != 0) {
        for (auto &e : placements_) {
            if (e.image == pl.image && e.placement_id == pl.placement_id) {
                pl.key = e.key;   // the same placement, moved: its children follow
                if (e.is_virtual) --virtual_count_;
                if (pl.is_virtual) ++virtual_count_;
                e = std::move(pl);
                ++revision_;
                return e.key;
            }
        }
    }
    pl.key = next_key_++;
    if (pl.is_virtual) ++virtual_count_;
    placements_.push_back(std::move(pl));
    ++revision_;
    return placements_.back().key;
}

void Graphics::put(const Cmd &c, Image &img, const GfxContext &ctx, Outcome &out, bool &changed) {
    Placement pl;
    pl.image = img.key;
    pl.image_id = img.id;
    pl.placement_id = img.id != 0 ? c.u32('p') : 0;   // an anonymous image's placements have no ids
    out.placement = pl.placement_id;
    pl.row = ctx.cursor_row;
    pl.col = ctx.cursor_col;
    pl.cols = std::max(0, c.i32('c'));
    pl.rows = std::max(0, c.i32('r'));
    pl.x_off = std::clamp(c.i32('X'), 0, std::max(ctx.cell_w - 1, 0));
    pl.y_off = std::clamp(c.i32('Y'), 0, std::max(ctx.cell_h - 1, 0));
    pl.z = static_cast<std::int32_t>(c.get('z'));
    pl.src_x = std::max(0, c.i32('x'));
    pl.src_y = std::max(0, c.i32('y'));
    pl.src_w = std::max(0, c.i32('w'));
    pl.src_h = std::max(0, c.i32('h'));
    pl.is_virtual = c.get('U') == 1;
    if (c.u32('P') != 0) {   // relative to another placement
        if (pl.is_virtual) {
            out.error = "EINVAL:A virtual placement cannot be relative";
            return;
        }
        const Image *pimg = find_id(c.u32('P'));
        const Placement *parent = nullptr;
        if (pimg != nullptr)
            for (const auto &e : placements_)
                if (e.image == pimg->key && e.placement_id == c.u32('Q')) { parent = &e; break; }
        if (parent == nullptr) {
            out.error = "ENOPARENT:The parent placement does not exist";
            return;
        }
        int depth = 1;
        for (const Placement *q = parent; q != nullptr;) {
            if (pl.placement_id != 0 && q->image == pl.image && q->placement_id == pl.placement_id) {
                out.error = "ECYCLE:The relative placement would make a cycle";
                return;
            }
            if (q->parent == 0) break;
            const Placement *up = nullptr;
            for (const auto &e : placements_)
                if (e.key == q->parent) { up = &e; break; }
            q = up;
            if (++depth > gfx::kMaxChain) {
                out.error = "ETOODEEP:The chain of relative placements is too deep";
                return;
            }
        }
        pl.parent = parent->key;
        pl.off_h = static_cast<std::int32_t>(c.get('H'));
        pl.off_v = static_cast<std::int32_t>(c.get('V'));
    }
    const bool moves = !pl.is_virtual && pl.parent == 0;
    const Geometry g = layout(pl, std::max(ctx.cell_w, 1), std::max(ctx.cell_h, 1));
    place(std::move(pl));
    if (moves) last_placed_ = Placed{g.rows, g.cols, c.get('C') != 1, false, false};
    changed = true;
}

} // namespace toe::term
