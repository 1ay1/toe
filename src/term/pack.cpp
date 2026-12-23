// SPDX-License-Identifier: MIT
//
// pack / unpack (toe/term/pack.hpp): a screen's cells, compactly, and back
// into the history log and the grid without the parser.

#include "toe/term/pack.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "toe/term/paint.hpp"
#include "toe/term/restore.hpp"
#include "toe/term/screen.hpp"

namespace toe::term {
namespace {

enum Op : std::uint8_t { kText = 0x01, kPen = 0x02, kLink = 0x03, kCell = 0x04 };

void put_varint(std::string &o, std::uint64_t v) {
    char b[10];
    int n = 0;
    while (v >= 0x80) {
        b[n++] = static_cast<char>(v | 0x80);
        v >>= 7;
    }
    b[n++] = static_cast<char>(v);
    o.append(b, static_cast<std::size_t>(n));
}

/// A colour: its kind, then 1 (indexed) or 3 (true colour) bytes.
char *put_color(char *w, const Color &c) {
    if (const auto i = c.as<IndexedColor>()) {
        *w++ = 1;
        *w++ = static_cast<char>(i->index);
    } else if (const auto t = c.as<TrueColor>()) {
        *w++ = 2;
        *w++ = static_cast<char>(t->rgb.r);
        *w++ = static_cast<char>(t->rgb.g);
        *w++ = static_cast<char>(t->rgb.b);
    }
    return w;
}

/// A pen: which of its parts aren't the default (a byte), then those parts
/// only -- a plain pen is two bytes, a green one four.
void put_pen(std::string &o, const Pen &p) {
    const auto a = static_cast<std::uint16_t>(p.attr);
    const std::uint8_t mask = (p.fg.index() ? 1 : 0) | (p.bg.index() ? 2 : 0) | (p.underline_color.index() ? 4 : 0) |
                              (a ? 8 : 0) | (p.underline != Underline::None ? 16 : 0);
    char b[24];
    char *w = b;
    *w++ = static_cast<char>(kPen);
    *w++ = static_cast<char>(mask);
    if (mask & 1) w = put_color(w, p.fg);
    if (mask & 2) w = put_color(w, p.bg);
    if (mask & 4) w = put_color(w, p.underline_color);
    if (mask & 8) *w++ = static_cast<char>(a & 0xff), *w++ = static_cast<char>(a >> 8);
    if (mask & 16) *w++ = static_cast<char>(p.underline);
    o.append(b, static_cast<std::size_t>(w - b));
}

/// The bytes of a pack, read with every length checked: a damaged pack
/// ends the read (ok = false), it never reads past the end.
struct Reader {
    const unsigned char *p, *e;
    bool ok = true;
    explicit Reader(std::string_view s) noexcept
        : p(reinterpret_cast<const unsigned char *>(s.data())), e(p + s.size()) {}
    std::uint64_t varint() noexcept {
        std::uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (p >= e) return ok = false, 0;
            const unsigned char b = *p++;
            v |= static_cast<std::uint64_t>(b & 0x7f) << shift;
            if (!(b & 0x80)) return v;
        }
        return ok = false, 0;
    }
    std::uint8_t byte() noexcept {
        if (p >= e) return ok = false, 0;
        return *p++;
    }
    std::string_view bytes(std::uint64_t n) noexcept {
        if (static_cast<std::uint64_t>(e - p) < n) return ok = false, std::string_view{};
        const std::string_view s(reinterpret_cast<const char *>(p), static_cast<std::size_t>(n));
        p += n;
        return s;
    }
    Color color() noexcept {
        const std::uint8_t k = byte();
        if (k == 1) return IndexedColor{byte()};
        if (k == 2) {
            const std::uint8_t r = byte(), g = byte(), b = byte();
            return TrueColor{Rgb{r, g, b}};
        }
        return ok = false, DefaultColor{};
    }
    Pen pen() noexcept {
        Pen out;
        const std::uint8_t mask = byte();
        if (mask & 1) out.fg = color();
        if (mask & 2) out.bg = color();
        if (mask & 4) out.underline_color = color();
        if (mask & 8) {
            const std::uint16_t lo = byte(), hi = byte();
            out.attr = static_cast<Attr>(lo | hi << 8);
        }
        if (mask & 16) out.underline = static_cast<Underline>(std::min<std::uint8_t>(byte(), 5));
        return out;
    }
    /// One UTF-8 codepoint (a bad byte reads as U+FFFD, one byte on).
    char32_t utf8() noexcept {
        if (p >= e) return ok = false, U' ';
        const unsigned char b = *p;
        if (b < 0x80) return ++p, b;
        int n = b >= 0xf0 ? 3 : b >= 0xe0 ? 2 : b >= 0xc0 ? 1 : -1;
        if (n < 0 || e - p <= n) return ++p, U'\uFFFD';
        char32_t cp = b & (0x3f >> n);
        for (int k = 1; k <= n; ++k) {
            if ((p[k] & 0xc0) != 0x80) return ++p, U'\uFFFD';
            cp = cp << 6 | (p[k] & 0x3f);
        }
        p += n + 1;
        return cp;
    }
};

/// The end of a hard line: its trailing plain blanks go (as LineLog keeps
/// lines, and as painting trims them).
std::size_t trimmed(std::span<const Cell> cells) noexcept {
    std::size_t n = cells.size();
    while (n > 0 && cells[n - 1].blank() && cells[n - 1].link == 0 && cells[n - 1].width == 1) --n;
    return n;
}

// A cell's look -- pen, width, marks, link: bytes [4, 24) of it, the pen's
// one padding byte (19) masked out -- as three loads, so finding where a
// run of same-looking cells ends costs three compares a cell.
// (width and marks share the half-word at byte 20 as bitfields.)
static_assert(offsetof(Cell, pen) == 4 && sizeof(Pen) == 16 && offsetof(Cell, link) == 22 && sizeof(Cell) == 24);
struct Look {
    std::uint64_t a, b;
    std::uint32_t c;
    explicit Look(const Cell &x) noexcept {
        const auto *p = reinterpret_cast<const unsigned char *>(&x);
        std::memcpy(&a, p + 4, 8);
        std::memcpy(&b, p + 12, 8);
        std::memcpy(&c, p + 20, 4);
        b &= 0x00ffffffffffffffull;  // (little-endian: byte 19, the pen's padding, is b's top byte)
    }
    bool operator==(const Look &) const noexcept = default;
};

void tail_of(std::string &out, const Model &m) {
    const Screen &s = m.screen;
    const int rows = s.size().rows;
    const auto st = s.cursor_state();
    if (st.top != 0 || st.bottom != rows - 1) out += "\x1b[" + std::to_string(st.top + 1) + ";" + std::to_string(st.bottom + 1) + "r";
    paint_modes(out, s);
    paint_restore(out, m);   // colours, keyboard stack, tab stops, progress, command marks
    paint_cursor_state(out, s);
    if (!m.title.empty()) out += "\x1b]2;" + m.title + "\x1b\\";
    if (!m.working_dir.empty()) out += "\x1b]7;" + m.working_dir + "\x1b\\";   // where the shell is
    // the region a program redraws in place (a resize crops it), last: the
    // cursor moves above are restoring, not a program climbing
    if (const auto &L = m.live; L.last.top >= 0) {
        const std::int64_t cur = static_cast<std::int64_t>(s.pushed_rows()) + s.cursor().row.get();
        out += "\x1b]toe;live;" + std::to_string(L.rising ? 1 : 0);
        for (const auto *r : {&L.last, &L.prev})
            if (r->top >= 0)
                for (const std::int64_t v : {r->top, r->from, r->low}) out += ";" + std::to_string(v - cur);
        out += "\x1b\\";
    }
}

void put_tail(std::string &out, std::string_view tail) {
    put_varint(out, tail.size());
    out += tail;
}

}  // namespace

// The screen's own storage, read and written in place (Screen's friend).
struct PackAccess {
    /// Every row, oldest first -- the log's (its cells in place: no row is
    /// painted first), the ring's scrollback, then the grid: f(cells, soft).
    /// A ring row is read only as far as it was ever written (a cell is 24
    /// bytes: reading whole rows to trim them was most of the time).
    template <class F> static void rows(const Screen &s, F &&f) {
        std::vector<Cell> scratch;
        if (!s.on_alt_) s.log_.each_row(scratch, [&](const Cell *c, std::uint32_t n, bool soft) { f(std::span<const Cell>(c, n), soft); });
        const std::size_t total = s.ring_.total();
        for (std::size_t a = 0; a < total; ++a) f(ring_row(s, a), s.ring_.wrapped_abs(a));
    }
    static std::span<const Cell> ring_row(const Screen &s, std::size_t a) {
        const auto cols = static_cast<std::size_t>(s.ring_.cols());
        const std::size_t n = s.ring_.wrapped_abs(a) || !s.ring_.fill_is_blank() ? cols : s.ring_.used_abs(a);
        return {s.ring_.abs_row(a), n};
    }
    template <class F> static void grid(const Screen &s, F &&f) {
        const std::size_t base = s.ring_.view_base();
        for (std::int32_t r = 0; r < s.size_.rows; ++r) f(ring_row(s, base + static_cast<std::size_t>(r)), s.ring_.wrapped_abs(base + static_cast<std::size_t>(r)));
    }

    /// The primary screen; then, on the alternate screen, a block of its own:
    /// the program's grid, as rows too (its soft wraps kept), and its modes.
    static void pack_primary(std::string &out, const Model &m, const Model *alt) {
        const Screen &s = m.screen;
        pack_begin(out, m, static_cast<std::size_t>(s.history_rows()));
        rows(s, [&](std::span<const Cell> c, bool soft) { pack_row(out, s, c, soft); });  // (history, then the grid: the ring holds both)
        std::string tail;
        tail_of(tail, m);
        if (alt) tail += "\x1b[?1049h";
        put_tail(out, tail);
        if (!alt) return;
        out.push_back(1);  // (an alternate screen follows)
        grid(alt->screen, [&](std::span<const Cell> c, bool soft) { pack_row(out, alt->screen, c, soft); });
        std::string at;
        tail_of(at, *alt);
        put_tail(out, at);
    }

    /// One row's cells, `n` of them, decoded into dst. Links and marks are
    /// interned into `s` as they come. False: damaged.
    static bool body(Screen &s, Reader &rd, Cell *dst, std::size_t n, bool &wide,
                     std::unordered_map<std::string, std::uint16_t> &links) {
        wide = false;
        Cell tmpl{};
        std::size_t i = 0;
        while (i < n) {
            switch (rd.byte()) {
                case kText: {
                    const std::uint64_t k = rd.varint();
                    if (!rd.ok || k > n - i) return false;
                    tmpl.width = 1;
                    tmpl.marks = 0;
                    const std::size_t end = i + static_cast<std::size_t>(k);
                    // every cell is a byte at least: checked once, then ASCII
                    // straight through, anything else decoded
                    if (static_cast<std::uint64_t>(rd.e - rd.p) < k) return false;
                    const unsigned char *q = rd.p;
                    for (; i < end && *q < 0x80; ++i, ++q) {
                        dst[i] = tmpl;
                        dst[i].cp = *q;
                    }
                    rd.p = q;
                    for (; i < end; ++i) {
                        dst[i] = tmpl;
                        dst[i].cp = rd.utf8();
                    }
                    if (!rd.ok) return false;
                    break;
                }
                case kPen: tmpl.pen = rd.pen(); break;
                case kLink: {
                    const std::string_view uri = rd.bytes(rd.varint());
                    if (uri.empty()) {
                        tmpl.link = 0;
                        break;
                    }
                    auto [it, fresh] = links.try_emplace(std::string(uri), std::uint16_t{0});
                    if (fresh) {
                        if (s.links_.size() >= 0xFFFE) s.links_.clear();
                        s.links_.emplace_back(uri);
                        it->second = static_cast<std::uint16_t>(s.links_.size());
                    }
                    tmpl.link = it->second;
                    break;
                }
                case kCell: {
                    Cell c = tmpl;
                    c.cp = static_cast<char32_t>(rd.varint());
                    c.width = std::min<std::uint8_t>(rd.byte(), 2) & 3u;
                    const std::uint64_t nm = rd.varint();
                    if (!rd.ok || nm > 64) return false;
                    c.marks = 0;
                    if (nm > 0) {
                        std::u32string seq;
                        for (std::uint64_t k = 0; k < nm; ++k) seq.push_back(static_cast<char32_t>(rd.varint()));
                        c.marks = s.intern_marks(seq) & 0x3FFFu;
                    }
                    wide = wide || c.width == 2;
                    dst[i++] = c;
                    break;
                }
                default: return false;
            }
            if (!rd.ok) return false;
        }
        return true;
    }

    /// History (as logical lines, into the log) and the grid (into the ring),
    /// read from `rd`; the screen is the pack's size already.
    static bool load(Screen &s, Reader &rd, std::uint64_t nhist);
    /// The grid's rows, straight into the ring (the one in use: the
    /// alternate screen's, once it's on).
    static bool load_grid(Screen &s, Reader &rd, std::unordered_map<std::string, std::uint16_t> &links);
    static void settle(Screen &s, std::uint64_t pushed);
    static void repaint(Screen &s) {
        s.stamp_all();
        s.touch();
    }
    /// A damaged pack: the half-read line's cells go (never a line of them).
    static void drop(Screen &s, std::size_t n) { s.log_.shrink(n); }
};

// ── packing ─────────────────────────────────────────────────────────────────

void pack_begin(std::string &out, const Model &m, std::size_t history_rows) {
    out += kPackMagic;
    put_varint(out, static_cast<std::uint64_t>(m.screen.size().cols));
    put_varint(out, static_cast<std::uint64_t>(m.screen.size().rows));
    put_varint(out, history_rows);
}

void pack_row(std::string &out, const Screen &s, std::span<const Cell> cells, bool soft) {
    const std::size_t n = soft ? cells.size() : trimmed(cells);
    put_varint(out, static_cast<std::uint64_t>(n) << 1 | (soft ? 1 : 0));
    Pen pen{};
    std::uint16_t link = 0;
    for (std::size_t i = 0; i < n;) {
        const Cell &c = cells[i];
        if (!(c.pen == pen)) put_pen(out, pen = c.pen);
        if (c.link != link) {
            link = c.link;
            const std::string_view uri = link ? s.link_uri(link) : std::string_view{};
            out.push_back(static_cast<char>(kLink));
            put_varint(out, uri.size());
            out += uri;
        }
        if (c.width == 1 && c.marks == 0) {  // a run of plain cells, as UTF-8
            const Look look(c);
            std::size_t j = i + 1;
            while (j < n && Look(cells[j]) == look) ++j;
            out.push_back(static_cast<char>(kText));
            put_varint(out, j - i);
            // written in place: room for the worst (4 bytes a cell), cut to what was written
            const std::size_t at = out.size();
            const Cell *src = cells.data();
            out.resize_and_overwrite(at + (j - i) * 4, [&](char *buf, std::size_t) {
                char *w = buf + at;
                for (; i < j; ++i) {
                    const char32_t cp = src[i].cp;
                    if (cp < 0x80) {
                        *w++ = static_cast<char>(cp);
                    } else if (cp < 0x800) {
                        *w++ = static_cast<char>(0xc0 | cp >> 6);
                        *w++ = static_cast<char>(0x80 | (cp & 0x3f));
                    } else if (cp < 0x10000) {
                        *w++ = static_cast<char>(0xe0 | cp >> 12);
                        *w++ = static_cast<char>(0x80 | (cp >> 6 & 0x3f));
                        *w++ = static_cast<char>(0x80 | (cp & 0x3f));
                    } else {
                        *w++ = static_cast<char>(0xf0 | (cp >> 18 & 0x07));
                        *w++ = static_cast<char>(0x80 | (cp >> 12 & 0x3f));
                        *w++ = static_cast<char>(0x80 | (cp >> 6 & 0x3f));
                        *w++ = static_cast<char>(0x80 | (cp & 0x3f));
                    }
                }
                return static_cast<std::size_t>(w - buf);
            });
            continue;
        }
        out.push_back(static_cast<char>(kCell));  // wide, a wide glyph's spacer, or with marks
        put_varint(out, c.cp);
        out.push_back(static_cast<char>(c.width));
        const std::u32string_view mk = c.marks ? s.marks_of(c) : std::u32string_view{};
        put_varint(out, mk.size());
        for (const char32_t m : mk) put_varint(out, m);
        ++i;
    }
}

void pack_end(std::string &out, const Model &m) {
    const Screen &s = m.screen;
    PackAccess::grid(s, [&](std::span<const Cell> c, bool soft) { pack_row(out, s, c, soft); });
    std::string tail;
    tail_of(tail, m);
    put_tail(out, tail);
}

std::string pack(const Model &m) {
    std::string out;
    if (!m.screen.on_alt_screen()) {
        out.reserve(64 + static_cast<std::size_t>(m.screen.history_rows() + m.screen.size().rows) * 48);
        PackAccess::pack_primary(out, m, nullptr);
        return out;
    }
    // A full-screen program: the screen under it (and its history) packed,
    // as it'll be when the program leaves; then the program's own screen.
    Model under = m;
    (void)feed_output(under, "\x1b[?1049l");
    if (under.screen.on_alt_screen()) return out;  // (it couldn't leave: nothing sane to pack)
    PackAccess::pack_primary(out, under, &m);
    return out;
}

// ── unpacking ─────────────────────────────────────────────────────────────

bool PackAccess::load(Screen &s, Reader &rd, std::uint64_t nhist) {
        const std::int32_t cols = s.size_.cols, rows = s.size_.rows;
        std::unordered_map<std::string, std::uint16_t> links;
        s.log_.clear();
        s.log_.set_width(cols);
        s.log_.reserve(static_cast<std::size_t>(rd.e - rd.p), nhist);  // (about a cell a byte: one allocation, not a doubling's copies)
        // History: soft rows join the next into one logical line. A soft
        // row painted with the blank a wide glyph that didn't fit leaves (it
        // starts the next row) drops that padding, as the line had it. A soft
        // row whose next is empty can't be one line with it (the line would
        // be a row short): it ends there, hard.
        std::size_t len = 0;  // the line so far: the last `len` cells grown in the log
        bool line_wide = false, pad = false, soft = false, wide = false;
        const auto push = [&](bool open) {
            (void)s.log_.push_grown(static_cast<std::uint32_t>(len), open, line_wide);
            len = 0;
            line_wide = false;
            pad = false;
        };
        for (std::uint64_t k = 0; k < nhist; ++k) {
            const std::uint64_t head = rd.varint();
            const std::size_t n = static_cast<std::size_t>(head >> 1);
            const bool was_soft = soft;
            soft = head & 1;
            if (!rd.ok || n > static_cast<std::size_t>(cols)) return drop(s, len), false;
            if (was_soft && n == 0 && len > 0) push(false);
            Cell *dst = s.log_.grow(n);
            if (!body(s, rd, dst, n, wide, links)) return drop(s, len + n), false;
            if (pad && n > 0 && dst[0].width == 2) {  // (the padding before it goes)
                std::memmove(dst - 1, dst, n * sizeof(Cell));
                s.log_.shrink(1);
                --len;
            }
            len += n;
            line_wide = line_wide || wide;
            pad = soft && n == static_cast<std::size_t>(cols) && s.log_.grown_end()[-1].blank() && s.log_.grown_end()[-1].link == 0;
            if (!soft) push(false);
        }
        // (the last history line soft-wraps into the grid's top row: open)
        if (soft && nhist > 0) push(true);
        if (const std::uint64_t h = s.log_.rows(); h > s.max_history_) s.log_.evict_rows(h - s.max_history_);
        s.ring_.reset_with_history(rows, cols, s.ring_spare(), 0, Cell{});
        return load_grid(s, rd, links);
}

bool PackAccess::load_grid(Screen &s, Reader &rd, std::unordered_map<std::string, std::uint16_t> &links) {
        const std::int32_t cols = s.size_.cols, rows = s.size_.rows;
        bool soft = false, wide = false;
        for (std::int32_t r = 0; r < rows; ++r) {
            Cell *dst = s.ring_.view_row(r);
            const std::uint64_t head = rd.varint();
            const std::size_t n = static_cast<std::size_t>(head >> 1);
            soft = head & 1;
            if (!rd.ok || n > static_cast<std::size_t>(cols) || !body(s, rd, dst, n, wide, links)) {
                // (what's left of the grid: blank, never half a row)
                for (std::int32_t q = r; q < rows; ++q) {
                    Cell *d = s.ring_.view_row(q);
                    std::fill(d, d + cols, Cell{});
                    s.ring_.set_view_wrapped(q, false);
                    s.ring_.set_view_wide(q, false);
                }
                return false;
            }
            std::fill(dst + n, dst + cols, Cell{});
            s.ring_.note_used(r, static_cast<std::int32_t>(n));
            s.ring_.set_view_wrapped(r, soft);
            s.ring_.set_view_wide(r, wide);
        }
        return true;
}

void PackAccess::settle(Screen &s, std::uint64_t pushed) {
        s.scroll_offset_ = 0;
        s.pushed_rows_ += pushed;  // (as many as feeding them would have scrolled)
        ++s.rewrites_;             // the history is a new one: caches over it start again
        s.push_epoch_ = s.history_epoch();
        s.log_cache_.clear();
        s.reflow_map_.clear();
        s.stamp_all();
        s.touch();
}

Extent pack_size(std::string_view packed) noexcept {
    if (!is_packed(packed)) return {};
    Reader rd(packed.substr(kPackMagic.size()));
    const std::uint64_t cols = rd.varint(), rows = rd.varint();
    if (!rd.ok || cols == 0 || rows == 0 || cols > 4096 || rows > 4096) return {};
    return Extent{static_cast<std::int32_t>(cols), static_cast<std::int32_t>(rows)};
}

bool unpack(Model &m, std::string_view packed, bool state) {
    if (!is_packed(packed)) return false;
    Reader rd(packed.substr(kPackMagic.size()));
    const std::uint64_t cols = rd.varint(), rows = rd.varint(), nhist = rd.varint();
    if (!rd.ok || cols == 0 || rows == 0 || cols > 4096 || rows > 4096) return false;
    // every history row costs at least its head byte: a count past what is left is damage,
    // not a reservation to make (load reserves a line per row up front)
    if (nhist > static_cast<std::uint64_t>(rd.e - rd.p)) return false;
    if (m.screen.on_alt_screen()) (void)feed_output(m, "\x1b[?1049l");
    const Extent was = m.screen.size();
    const Extent at{static_cast<std::int32_t>(cols), static_cast<std::int32_t>(rows)};
    if (was.cols != at.cols || was.rows != at.rows) resize(m, at);
    bool ok = PackAccess::load(m.screen, rd, nhist);
    PackAccess::settle(m.screen, nhist);
    if (ok) {
        const std::string_view tail = rd.bytes(rd.varint());
        ok = rd.ok;
        if (ok && state) (void)feed_output(m, tail);
    }
    // a full-screen program's screen, over it (the tail switched to it)
    if (ok && state && rd.p < rd.e && m.screen.on_alt_screen()) {
        std::unordered_map<std::string, std::uint16_t> links;
        ok = rd.byte() == 1 && PackAccess::load_grid(m.screen, rd, links);
        PackAccess::repaint(m.screen);
        if (ok) {
            const std::string_view tail = rd.bytes(rd.varint());
            ok = rd.ok;
            if (ok) (void)feed_output(m, tail);
        }
    }
    if (was.cols != at.cols || was.rows != at.rows) resize(m, was);
    return ok;
}

}  // namespace toe::term
