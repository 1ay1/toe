// SPDX-License-Identifier: MIT
//
// toe::term restore (include/toe/term/restore.hpp).

#include "toe/term/restore.hpp"

#include "toe/term/graphics.hpp"
#include "toe/thp/inband.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace toe::term {

namespace {

void num(std::string &out, long long v) { out += std::to_string(v); }

void rgb(std::string &out, Rgb c) {
    static constexpr char kHex[] = "0123456789abcdef";
    out += "rgb:";
    for (const std::uint8_t v : {c.r, c.g, c.b}) {
        out.push_back(kHex[v >> 4]);
        out.push_back(kHex[v & 15]);
        out.push_back('/');
    }
    out.pop_back();
}

/// One colour edit, as the OSC that made it.
void color_edit(std::string &out, const Screen::ColorEdit &e) {
    using T = Screen::ColorEdit::Target;
    const auto osc = [&](int n, const char *mid, bool with_rgb) {
        out += "\x1b]";
        num(out, n);
        out += mid;
        if (with_rgb) rgb(out, e.rgb);
        out += "\x1b\\";
    };
    switch (e.target) {
        case T::index:
            if (e.reset) {
                out += "\x1b]104;";
                num(out, e.index);
                out += "\x1b\\";
            } else {
                out += "\x1b]4;";
                num(out, e.index);
                out += ';';
                rgb(out, e.rgb);
                out += "\x1b\\";
            }
            break;
        case T::fg: e.reset ? osc(110, "", false) : osc(10, ";", true); break;
        case T::bg: e.reset ? osc(111, "", false) : osc(11, ";", true); break;
        case T::cursor: e.reset ? osc(112, "", false) : osc(12, ";", true); break;
        case T::dynamic: e.reset ? osc(100 + e.index, "", false) : osc(e.index, ";", true); break;
        case T::special:
            out += e.reset ? "\x1b]105;" : "\x1b]5;";
            num(out, e.index);
            if (!e.reset) {
                out += ';';
                rgb(out, e.rgb);
            }
            out += "\x1b\\";
            break;
        case T::all: out += "\x1b]104\x1b\\"; break;
        case T::everything: out += "\x1b]104\x1b\\\x1b]110\x1b\\\x1b]111\x1b\\\x1b]112\x1b\\"; break;
    }
}

void hex(std::string &out, std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (const char c : s) {
        out.push_back(kHex[static_cast<unsigned char>(c) >> 4]);
        out.push_back(kHex[static_cast<unsigned char>(c) & 15]);
    }
}

/// Fields of one block, comma-separated, read in order.
struct Fields {
    std::string_view s;
    bool ok = true;
    std::string_view next() {
        const auto c = s.find(',');
        std::string_view f = s.substr(0, c);
        s = c == std::string_view::npos ? std::string_view{} : s.substr(c + 1);
        return f;
    }
    std::int64_t integer() {
        const std::string_view f = next();
        std::int64_t v = 0;
        const auto r = std::from_chars(f.data(), f.data() + f.size(), v);
        ok = ok && r.ec == std::errc{} && r.ptr == f.data() + f.size();
        return v;
    }
    std::string unhex() {
        const std::string_view f = next();
        std::string out;
        if (f.size() % 2 != 0) ok = false;
        const auto nib = [&](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            ok = false;
            return 0;
        };
        for (std::size_t i = 0; i + 1 < f.size(); i += 2) out.push_back(static_cast<char>(nib(f[i]) << 4 | nib(f[i + 1])));
        return out;
    }
};

}  // namespace

void paint_pictures(std::string &out, const Screen &s) {
    const Graphics &g = s.graphics();
    if (!g.has_images()) return;
    // newest first, up to a budget: a reattach must stay quick
    constexpr std::size_t kBudget = std::size_t{32} << 20;
    std::vector<const Image *> imgs;
    for (const auto &[k, img] : g.images()) {
        const bool placed = std::ranges::any_of(g.placements(), [&](const Placement &p) { return p.image == k; });
        if (placed || img.id != 0 || img.number != 0) imgs.push_back(&img);   // (one nothing can name or show: gone)
    }
    std::ranges::sort(imgs, [](const Image *a, const Image *b) { return a->created > b->created; });
    std::size_t spent = 0;
    std::uint32_t spare = 0x7f000000u;   // ids for anonymous ones, while they travel
    for (const Image *img : imgs) {
        const std::size_t n = img->rgba.size();
        if (n == 0 || n != static_cast<std::size_t>(img->width) * static_cast<std::size_t>(img->height) * 4 || spent + n > kBudget) continue;
        spent += n;
        std::uint32_t id = img->id;
        if (id == 0)
            while (g.image(++spare) != nullptr) {}
        if (id == 0) id = spare;
        // the pixels as they show now: a kitty transmission (q=2: no answer to anyone)
        const std::string b64 = thp::inband::encode_base64(std::string_view{reinterpret_cast<const char *>(img->rgba.data()), n});
        constexpr std::size_t kChunk = 4096;
        for (std::size_t at = 0; at < b64.size() || at == 0; at += kChunk) {
            const bool last = at + kChunk >= b64.size();
            out += "\x1b_G";
            if (at == 0) {
                out += "a=t,f=32,q=2,s=";
                num(out, img->width);
                out += ",v=";
                num(out, img->height);
                out += ",i=";
                num(out, id);
                out += ',';
            }
            out += last ? "m=0;" : "m=1;";
            out.append(b64, at, std::min(kChunk, b64.size() - at));
            out += "\x1b\\";
            if (last) break;
        }
        // ...and where it was
        out += "\x1b]toe;picture;";
        num(out, id);
        out += img->id == 0 ? ";1;" : ";0;";
        num(out, img->number);
        out += img->transient ? ";1" : ";0";
        for (const Placement &p : g.placements()) {
            if (p.image != img->key) continue;
            out += ';';
            const int flags = (p.is_virtual ? 1 : 0) | (p.sixel ? 2 : 0) | (p.inline_image ? 4 : 0) | (p.stretch ? 8 : 0);
            for (const long long v : {static_cast<long long>(p.placement_id), static_cast<long long>(p.row), static_cast<long long>(p.col),
                                      static_cast<long long>(p.cols), static_cast<long long>(p.rows), static_cast<long long>(p.x_off),
                                      static_cast<long long>(p.y_off), static_cast<long long>(p.dst_w), static_cast<long long>(p.dst_h),
                                      static_cast<long long>(p.z), static_cast<long long>(p.src_x), static_cast<long long>(p.src_y),
                                      static_cast<long long>(p.src_w), static_cast<long long>(p.src_h)}) {
                num(out, v);
                out += ',';
            }
            num(out, flags);
        }
        out += "\x1b\\";
    }
}

bool apply_picture(Model &m, std::string_view payload) {
    const auto take = [&]() -> std::string_view {
        const auto semi = payload.find(';');
        std::string_view f = payload.substr(0, semi);
        payload = semi == std::string_view::npos ? std::string_view{} : payload.substr(semi + 1);
        return f;
    };
    Fields head{take()};
    const auto id = static_cast<std::uint32_t>(head.integer());
    Fields an{take()}, nb{take()}, tr{take()};
    const bool anonymous = an.integer() != 0;
    const auto number = static_cast<std::uint32_t>(nb.integer());
    const bool transient = tr.integer() != 0;
    if (!head.ok || !an.ok || !nb.ok || !tr.ok) return false;
    std::vector<Placement> pls;
    while (!payload.empty()) {
        Fields f{take()};
        Placement p;
        p.placement_id = static_cast<std::uint32_t>(f.integer());
        p.row = static_cast<std::int32_t>(f.integer());
        p.col = static_cast<std::int32_t>(f.integer());
        p.cols = static_cast<int>(f.integer());
        p.rows = static_cast<int>(f.integer());
        p.x_off = static_cast<int>(f.integer());
        p.y_off = static_cast<int>(f.integer());
        p.dst_w = static_cast<int>(f.integer());
        p.dst_h = static_cast<int>(f.integer());
        p.z = static_cast<std::int32_t>(f.integer());
        p.src_x = static_cast<int>(f.integer());
        p.src_y = static_cast<int>(f.integer());
        p.src_w = static_cast<int>(f.integer());
        p.src_h = static_cast<int>(f.integer());
        const std::int64_t flags = f.integer();
        if (!f.ok) return false;
        p.is_virtual = (flags & 1) != 0;
        p.sixel = (flags & 2) != 0;
        p.inline_image = (flags & 4) != 0;
        p.stretch = (flags & 8) != 0;
        pls.push_back(p);
    }
    return m.screen.adopt_picture(id, anonymous, number, transient, std::move(pls));
}

void paint_restore(std::string &out, const Model &m) {
    const Screen &s = m.screen;
    // the colours the program set, over whatever the new terminal's own are
    for (const Screen::ColorEdit &e : s.color_edits()) color_edit(out, e);
    // the keyboard protocol's whole stack: base, then each push
    if (const auto &st = s.kitty_keyboard_stack(s.on_alt_screen()); st.size() > 1) {
        out += "\x1b[=";
        num(out, st.front());
        out += ";1u";
        for (std::size_t i = 1; i < st.size(); ++i) {
            out += "\x1b[>";
            num(out, st[i]);
            out += 'u';
        }
    }
    // tab stops, when they aren't every 8th column
    const auto &tabs = s.tab_stops();
    bool plain = true;
    for (std::size_t c = 0; c < tabs.size() && plain; ++c) plain = tabs[c] == (c % 8 == 0 && c != 0);
    if (!plain) {
        out += "\x1b[3g";
        for (std::size_t c = 0; c < tabs.size(); ++c)
            if (tabs[c]) {
                out += "\x1b[";
                num(out, static_cast<long long>(c) + 1);
                out += "G\x1bH";
            }
    }
    if (m.progress.state != Progress::State::none) {
        out += "\x1b]9;4;";
        num(out, static_cast<int>(m.progress.state));
        out += ';';
        num(out, m.progress.percent);
        out += "\x1b\\";
    }
    // the shell's command marks: rows as they are here, with this screen's
    // history count, so the other end can shift them onto its own
    if (!m.commands.empty() || m.commands.zone() != ShellZone::unknown) {
        out += "\x1b]toe;cmdlog;";
        num(out, s.history_rows());
        out += ';';
        num(out, static_cast<int>(m.commands.zone()));
        for (const CommandBlock &b : m.commands.blocks()) {
            out += ';';
            for (const std::int64_t v : {static_cast<std::int64_t>(b.id), b.prompt_row, b.input_row, static_cast<std::int64_t>(b.input_col),
                                         b.output_row, b.end_row, b.start_ms, b.end_ms}) {
                num(out, v);
                out += ',';
            }
            if (b.exit_code) num(out, *b.exit_code);
            else out += '-';
            out += ',';
            hex(out, b.cwd);
            if (!b.line.empty()) {   // (an older end stops reading at the folder)
                out += ',';
                hex(out, b.line);
            }
        }
        out += "\x1b\\";
    }
    paint_pictures(out, s);
}

bool apply_cmdlog(Model &m, std::string_view payload) {
    const auto take = [&]() -> std::string_view {
        const auto semi = payload.find(';');
        std::string_view f = payload.substr(0, semi);
        payload = semi == std::string_view::npos ? std::string_view{} : payload.substr(semi + 1);
        return f;
    };
    Fields head{take()};
    const std::int64_t their_history = head.integer();
    Fields zf{take()};
    const std::int64_t zone = zf.integer();
    if (!head.ok || !zf.ok || zone < 0 || zone > static_cast<int>(ShellZone::output)) return false;
    // their row r is ours r + shift: the same screen, maybe more (or less) history
    const std::int64_t shift = m.screen.history_rows() - their_history;
    std::deque<CommandBlock> blocks;
    while (!payload.empty()) {
        Fields f{take()};
        CommandBlock b;
        b.id = static_cast<std::uint64_t>(f.integer());
        const auto row = [&] {
            const std::int64_t r = f.integer();
            return r < 0 ? r : r + shift;
        };
        b.prompt_row = row();
        b.input_row = row();
        b.input_col = static_cast<std::int32_t>(f.integer());
        b.output_row = row();
        b.end_row = row();
        b.start_ms = f.integer();
        b.end_ms = f.integer();
        if (const std::string_view code = f.next(); code != "-") {
            int v = 0;
            const auto r = std::from_chars(code.data(), code.data() + code.size(), v);
            if (r.ec != std::errc{}) return false;
            b.exit_code = v;
        }
        b.cwd = f.unhex();
        b.line = f.unhex();   // (none from an older end: read off the rows)
        if (!f.ok) return false;
        if (b.prompt_row >= 0) blocks.push_back(std::move(b));   // (its prompt fell off this end's history: gone)
    }
    m.commands.restore(std::move(blocks), static_cast<ShellZone>(zone));
    m.shell_zone = static_cast<Model::ShellZone>(zone);
    return true;
}

}  // namespace toe::term
