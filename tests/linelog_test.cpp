// SPDX-License-Identifier: LGPL-2.0-or-later
//
// linelog_test -- LineLog's row view against a naive re-wrap, exhaustively:
// random logical lines (wide glyphs, blanks, colours), stored both as owned
// copies and as rows referenced IN PLACE in a frozen ring arena (wrapping
// around its end), read back at every width 1..40, under eviction (the cap),
// drop_back_rows (a widen), extend_open and take_open. Every row's cells,
// padding and soft flag must equal re-wrapping the line by hand.

#include <cstdio>
#include <memory>
#include <random>
#include <vector>

#include "toe/term/linelog.hpp"

using namespace toe::term;

namespace {

int failures = 0;

struct Ref {   // the reference: lines as plain vectors
    std::vector<std::vector<Cell>> lines;
    bool open = false;
};

/// Rows of the reference at width w: {cells padded to w, soft}.
std::vector<std::pair<std::vector<Cell>, bool>> ref_rows(const Ref &r, std::int32_t w) {
    std::vector<std::pair<std::vector<Cell>, bool>> out;
    for (std::size_t li = 0; li < r.lines.size(); ++li) {
        const auto &ln = r.lines[li];
        const auto len = static_cast<std::uint32_t>(ln.size());
        std::uint32_t at = 0;
        do {
            const std::uint32_t take = LineLog::take_at([&](std::uint32_t i) -> const Cell & { return ln[i]; }, len, at, w);
            std::vector<Cell> row(static_cast<std::size_t>(w), Cell{});
            for (std::uint32_t i = 0; i < take && i < static_cast<std::uint32_t>(w); ++i) row[i] = ln[at + i];
            const bool more = at + take < len;
            out.emplace_back(std::move(row), more || (li + 1 == r.lines.size() && r.open));
            at += take;
        } while (at < len);
    }
    return out;
}

Cell rnd_cell(std::mt19937_64 &rng) {
    Cell c;
    const int k = static_cast<int>(rng() % 100);
    if (k < 15) return c;   // blank
    c.cp = U'a' + static_cast<char32_t>(rng() % 26);
    if (k % 7 == 0) c.pen.fg = IndexedColor{static_cast<std::uint8_t>(rng() % 16)};
    return c;
}

std::vector<Cell> rnd_line(std::mt19937_64 &rng) {
    std::vector<Cell> v;
    const int n = static_cast<int>(rng() % 70);
    for (int i = 0; i < n; ++i) {
        if (rng() % 10 == 0) {   // a wide pair
            Cell lead = rnd_cell(rng);
            lead.cp = U'\x4e2d';
            lead.width = 2;
            Cell sp{};
            sp.width = 0;
            sp.pen = lead.pen;
            v.push_back(lead);
            v.push_back(sp);
        } else {
            v.push_back(rnd_cell(rng));
        }
    }
    return v;
}

void check(const LineLog &log, const Ref &r, std::int32_t w, const char *what, unsigned seed) {
    const auto want = ref_rows(r, w);
    if (log.rows() != want.size()) {
        std::printf("FAIL %s seed %u w %d: rows %llu want %zu\n", what, seed, w,
                    static_cast<unsigned long long>(log.rows()), want.size());
        ++failures;
        return;
    }
    std::vector<Cell> got(static_cast<std::size_t>(w));
    for (std::size_t k = 0; k < want.size(); ++k) {
        bool soft = false;
        (void)log.paint(k, got.data(), w, soft);
        if (got != want[k].first || soft != want[k].second) {
            std::printf("FAIL %s seed %u w %d row %zu: %s\n", what, seed, w, k,
                        soft != want[k].second ? "soft flag" : "cells");
            ++failures;
            return;
        }
    }
}

/// Push `line` into the log in place: lay it out as rows of `cols` in a
/// frozen ring arena of `cap` slots starting at slot `slot` (wrapping).
void push_frozen(LineLog &log, const std::vector<Cell> &line, std::int32_t cols, std::size_t cap, std::size_t slot,
                 bool open, std::vector<std::shared_ptr<LineLog::Frozen>> &keep) {
    auto f = std::make_shared<LineLog::Frozen>();
    f->owner.reset(cap * static_cast<std::size_t>(cols), cap * static_cast<std::size_t>(cols), Cell{});
    f->data = f->owner.data();
    f->cap = cap;
    f->cols = cols;
    auto *data = const_cast<Cell *>(f->data);
    for (std::size_t i = 0; i < line.size(); ++i) {
        std::size_t s = slot + i / static_cast<std::size_t>(cols);
        if (s >= cap) s -= cap;
        data[s * static_cast<std::size_t>(cols) + i % static_cast<std::size_t>(cols)] = line[i];
    }
    keep.push_back(f);
    log.push_inplace(f, slot, static_cast<std::uint32_t>(line.size()), open);
}

// ── the packed encoding ─────────────────────────────────────────────────────
// Owned lines of plain one-byte glyphs are held packed (a byte a cell plus
// style runs). Nothing may tell: every check below compares against the
// reference re-wrap, or against a log with packing off.

Pen style(int k) {
    Pen p;
    switch (k % 4) {
    case 1: p.fg = IndexedColor{static_cast<std::uint8_t>(1 + k / 4 % 15)}; break;
    case 2: p.bg = TrueColor{toe::Rgb{static_cast<std::uint8_t>(k), 40, 200}}; break;
    case 3: p.attr = Attr::Bold | Attr::Underline; p.underline = Underline::Curly; break;
    default: break;
    }
    return p;
}

std::vector<Cell> ascii(const char *s, const Pen &pen = Pen{}, std::uint16_t link = 0) {
    std::vector<Cell> v;
    for (; *s; ++s) {
        Cell c;
        c.cp = static_cast<unsigned char>(*s);
        c.pen = pen;
        c.link = link;
        v.push_back(c);
    }
    return v;
}

/// A history-like line: mostly printable ASCII in a few style runs, now
/// and then something that cannot pack (a wide pair, marks, a non-Latin-1
/// glyph), sometimes trailing blanks (recut trims those).
std::vector<Cell> mixed_line(std::mt19937_64 &rng) {
    std::vector<Cell> v;
    const int n = static_cast<int>(rng() % 90);
    const bool odd = rng() % 5 == 0;
    int k = static_cast<int>(rng() % 8);
    std::uint16_t link = 0;
    for (int i = 0; i < n; ++i) {
        if (rng() % 12 == 0) k = static_cast<int>(rng() % 8);
        if (rng() % 20 == 0) link = rng() % 3 == 0 ? static_cast<std::uint16_t>(1 + rng() % 3) : 0;
        Cell c;
        c.cp = rng() % 8 == 0 ? U' ' : U'!' + static_cast<char32_t>(rng() % 94);
        c.pen = style(k);
        c.link = link;
        if (rng() % 40 == 0) c.cp = 0xe9;   // Latin-1: still one byte
        if (odd && rng() % 15 == 0) {
            switch (rng() % 3) {
            case 0: {
                c.cp = U'\x4e2d';
                c.width = 2;
                Cell sp{};
                sp.width = 0;
                sp.pen = c.pen;
                v.push_back(c);
                v.push_back(sp);
                continue;
            }
            case 1: c.marks = 1; break;
            default: c.cp = U'\x3bb'; break;
            }
        }
        v.push_back(c);
    }
    if (rng() % 4 == 0)
        for (int i = static_cast<int>(rng() % 4); i >= 0; --i) v.push_back(Cell{});
    return v;
}

using Rows = std::vector<std::pair<std::vector<Cell>, bool>>;
Rows walk(const LineLog &log) {
    Rows out;
    std::vector<Cell> scratch;
    log.each_row(scratch, [&](const Cell *c, std::uint32_t n, bool soft) {
        out.emplace_back(std::vector<Cell>(c, c + n), soft);
    });
    return out;
}

/// Everything observable about two logs at their (equal) current width.
bool same(const LineLog &a, const LineLog &b, const char *what, unsigned seed) {
    const auto fail = [&](const char *why) {
        std::printf("FAIL packed-vs-raw %s seed %u w %d: %s\n", what, seed, a.width(), why);
        ++failures;
        return false;
    };
    if (a.width() != b.width()) return fail("width");
    if (a.rows() != b.rows()) return fail("rows");
    if (a.open() != b.open() || a.next_id() != b.next_id() || a.last_len() != b.last_len()) return fail("open/ids");
    const std::int32_t w = a.width();
    std::vector<Cell> ga(static_cast<std::size_t>(w)), gb(static_cast<std::size_t>(w));
    for (std::uint64_t k = 0; k < a.rows(); ++k) {
        bool sa = false, sb = false;
        const auto na = a.paint(k, ga.data(), w, sa);
        const auto nb = b.paint(k, gb.data(), w, sb);
        if (na != nb || ga != gb) return fail("paint cells");
        if (sa != sb || a.soft(k) != b.soft(k) || a.soft(k) != sa) return fail("soft");
        if (a.line_at(k) != b.line_at(k)) return fail("line_at");
    }
    std::vector<std::pair<std::uint64_t, std::uint32_t>> la, lb;
    a.each_line([&](std::uint64_t id, std::uint32_t len) { la.emplace_back(id, len); });
    b.each_line([&](std::uint64_t id, std::uint32_t len) { lb.emplace_back(id, len); });
    if (la != lb) return fail("each_line");
    for (const auto &[id, len] : la)
        if (a.first_row(id) != b.first_row(id)) return fail("first_row");
    if (walk(a) != walk(b)) return fail("each_row");
    return true;
}

/// A frozen arena holding `line` from slot `slot`, row-major at `cols`.
LineLog::FrozenPtr frozen_of(const std::vector<Cell> &line, std::int32_t cols, std::size_t cap, std::size_t slot) {
    auto f = std::make_shared<LineLog::Frozen>();
    f->owner.reset(cap * static_cast<std::size_t>(cols), cap * static_cast<std::size_t>(cols), Cell{});
    f->data = f->owner.data();
    f->cap = cap;
    f->cols = cols;
    auto *data = const_cast<Cell *>(f->data);
    for (std::size_t i = 0; i < line.size(); ++i) {
        std::size_t s = slot + i / static_cast<std::size_t>(cols);
        if (s >= cap) s -= cap;
        data[s * static_cast<std::size_t>(cols) + i % static_cast<std::size_t>(cols)] = line[i];
    }
    return f;
}

/// Random operation sequences, applied alike to a packing log and a raw one.
void differential() {
    for (unsigned seed = 1; seed <= 250 && failures == 0; ++seed) {
        std::mt19937_64 rng(seed * 0xD1B54A32D192ED03ull);
        LineLog a, b;
        b.set_packing(false);
        const auto both = [&](auto &&f) { f(a); f(b); };
        std::int32_t w = 1 + static_cast<std::int32_t>(rng() % 50);
        both([&](LineLog &l) { l.set_width(w); });
        const int ops = 30 + static_cast<int>(rng() % 30);
        for (int op = 0; op < ops && failures == 0; ++op) {
            const int k = static_cast<int>(rng() % 100);
            const char *what = "push_owned";
            if (k < 35) {
                auto line = mixed_line(rng);
                const bool open = rng() % 3 == 0;
                both([&](LineLog &l) { l.push_owned(line.data(), static_cast<std::uint32_t>(line.size()), open); });
            } else if (k < 42) {
                what = "push_inplace";
                auto line = mixed_line(rng);
                const std::int32_t cols = 1 + static_cast<std::int32_t>(rng() % 30);
                const std::size_t rows = line.empty() ? 1 : (line.size() + static_cast<std::size_t>(cols) - 1) / static_cast<std::size_t>(cols);
                const std::size_t cap = rows + rng() % 4;
                const std::size_t slot = static_cast<std::size_t>(rng() % cap);
                auto f = frozen_of(line, cols, cap, slot);
                const bool open = rng() % 3 == 0;
                both([&](LineLog &l) { l.push_inplace(f, slot, static_cast<std::uint32_t>(line.size()), open); });
            } else if (k < 60) {
                what = "extend_open";
                if (!a.open()) continue;
                std::vector<Cell> more = rng() % 3 == 0 ? mixed_line(rng) : ascii("spilled row text ", style(static_cast<int>(rng() % 3)));
                const bool still = rng() % 4 != 0;
                both([&](LineLog &l) { l.extend_open(more.data(), static_cast<std::uint32_t>(more.size()), still); });
            } else if (k < 70) {
                what = "set_width";
                w = 1 + static_cast<std::int32_t>(rng() % 50);
                both([&](LineLog &l) { l.set_width(w); });
            } else if (k < 78) {
                what = "evict_rows";
                const std::uint64_t n = a.rows() == 0 ? 0 : rng() % (a.rows() / 2 + 2);
                both([&](LineLog &l) { l.evict_rows(n); });
            } else if (k < 85) {
                what = "drop_back_rows";
                const std::uint64_t n = rng() % 6;
                both([&](LineLog &l) { l.drop_back_rows(std::min(n, l.rows())); });
            } else if (k < 93) {
                what = "recut";
                std::vector<std::pair<std::uint64_t, std::uint32_t>> ma, mb;
                a.recut(ma);
                b.recut(mb);
                if (ma != mb) { std::printf("FAIL packed-vs-raw recut map seed %u\n", seed); ++failures; }
            } else if (k < 98) {
                what = "take_open";
                if (!a.open()) continue;
                std::vector<Cell> ta, tb;
                if (a.take_open(ta) != b.take_open(tb) || ta != tb) { std::printf("FAIL packed-vs-raw take_open seed %u\n", seed); ++failures; }
            } else {
                what = "clear";
                both([&](LineLog &l) { l.clear(); l.set_width(w); });
            }
            if (!same(a, b, what, seed)) break;
            if (op % 8 == 7) {   // the whole history at other widths too
                for (const std::int32_t w2 : {1, 7, 13, 80, w}) {
                    both([&](LineLog &l) { l.set_width(w2); });
                    if (!same(a, b, "rewidth", seed)) break;
                }
            }
        }
    }
}

void expect(bool ok, const char *what) {
    if (!ok) { std::printf("FAIL %s\n", what); ++failures; }
}

/// Which lines pack: bytes_used tells (a raw line costs the same either way).
void which_pack() {
    const auto cost = [](const std::vector<Cell> &line, bool packing) {
        LineLog l;
        l.set_packing(packing);
        l.set_width(10);
        l.push_owned(line.data(), static_cast<std::uint32_t>(line.size()), false);
        return l.bytes_used();
    };
    const auto packs = [&](const std::vector<Cell> &line) { return cost(line, true) < cost(line, false); };
    auto plain = ascii("the quick brown fox jumps over the lazy dog");
    expect(packs(plain), "plain ASCII packs");
    auto latin = plain;
    latin[3].cp = 0xe9;
    expect(packs(latin), "Latin-1 packs");
    auto wide = plain;
    wide[3].cp = U'\x4e2d';
    wide[3].width = 2;
    wide[4] = Cell{};
    wide[4].width = 0;
    expect(packs(wide), "a wide glyph packs (glyph words)");
    auto marked = plain;
    marked[5].marks = 7;
    expect(packs(marked), "marks pack (glyph words)");
    auto many_marks = plain;
    many_marks[5].marks = 600;
    expect(!packs(many_marks), "a mark index past nine bits stays raw");
    auto greek = plain;
    greek[6].cp = U'\x3bb';
    expect(packs(greek), "non-Latin-1 packs (glyph words)");
    auto emoji = plain;
    emoji[8].cp = U'\x1F600';
    emoji[8].width = 2;
    emoji[8].marks = 511;
    emoji[9] = Cell{};
    emoji[9].width = 0;
    // pens and links: every cell must come back exactly
    std::vector<Cell> styled;
    for (int i = 0; i < 9; ++i) {
        auto part = ascii("abc ", style(i), static_cast<std::uint16_t>(i % 3));
        styled.insert(styled.end(), part.begin(), part.end());
    }
    expect(packs(styled), "mixed pens/links pack");
    Ref ref;
    ref.lines = {plain, latin, wide, marked, many_marks, greek, emoji, styled, {}};
    LineLog l;
    for (const auto &ln : ref.lines) l.push_owned(ln.data(), static_cast<std::uint32_t>(ln.size()), false);
    for (std::int32_t w = 1; w <= 50; ++w) { l.set_width(w); check(l, ref, w, "which_pack", 0); }
}

/// extend_open: in place while it packs (O(appended): no dead copies of
/// the line pile up), re-encoded raw once it doesn't.
void extend_in_place() {
    LineLog l;
    l.set_width(80);
    Ref ref;
    ref.open = true;
    auto head = ascii("$ make", style(1));
    l.push_owned(head.data(), static_cast<std::uint32_t>(head.size()), true);
    ref.lines.push_back(head);
    auto chunk = ascii("0123456789", style(2));
    for (int i = 0; i < 1000; ++i) {
        l.extend_open(chunk.data(), static_cast<std::uint32_t>(chunk.size()), true);
        ref.lines.back().insert(ref.lines.back().end(), chunk.begin(), chunk.end());
    }
    // 10006 bytes and two runs; re-encoding each time would leave ~5 MB dead
    expect(l.bytes_used() < 10006 + 1024, "extend_open appends packed lines in place");
    for (const std::int32_t w : {1, 9, 80, 333}) { l.set_width(w); check(l, ref, w, "extend packed", 0); }
    // a new style: a new run, still in place
    auto bold = ascii("BOLD", style(3), 2);
    l.extend_open(bold.data(), static_cast<std::uint32_t>(bold.size()), true);
    ref.lines.back().insert(ref.lines.back().end(), bold.begin(), bold.end());
    expect(l.bytes_used() < 10010 + 1024, "extend_open adds a run in place");
    l.set_width(77);
    check(l, ref, 77, "extend new run", 0);
    // not last in the arenas any more (a closed line behind it): re-encoded
    {
        LineLog m;
        m.set_width(20);
        Ref r2;
        auto x = ascii("first line, open");
        m.push_owned(x.data(), static_cast<std::uint32_t>(x.size()), true);
        r2.lines.push_back(x);
        auto f = frozen_of(ascii("in place, open"), 8, 3, 1);
        m.push_inplace(f, 1, 14, true);
        r2.lines.push_back(ascii("in place, open"));
        auto y = ascii(" + more", style(1));
        m.extend_open(y.data(), static_cast<std::uint32_t>(y.size()), false);   // in place -> owned, packed
        r2.lines.back().insert(r2.lines.back().end(), y.begin(), y.end());
        r2.open = false;
        for (std::int32_t w = 1; w <= 30; ++w) { m.set_width(w); check(m, r2, w, "extend in-place line", 0); }
    }
    // a wide glyph: the whole line re-encodes as glyph words, then grows so
    std::vector<Cell> wide(2);
    wide[0].cp = U'\x4e2d';
    wide[0].width = 2;
    wide[1].width = 0;
    l.extend_open(wide.data(), 2, true);
    ref.lines.back().insert(ref.lines.back().end(), wide.begin(), wide.end());
    expect(l.bytes_used() > 10000 * 4 && l.bytes_used() < 10000 * 8, "a wide glyph re-encodes the line as words");
    const std::size_t before = l.bytes_used();
    l.extend_open(chunk.data(), static_cast<std::uint32_t>(chunk.size()), false);
    expect(l.bytes_used() < before + chunk.size() * 8, "a word line grows in place");
    ref.lines.back().insert(ref.lines.back().end(), chunk.begin(), chunk.end());
    ref.open = false;
    for (const std::int32_t w : {1, 2, 3, 9, 80, 333}) { l.set_width(w); check(l, ref, w, "extend words", 0); }
}

/// Rows evicted from the head of a packed line, settled at a width change;
/// rows dropped off its tail; recut of packed lines with trailing blanks.
void cut_packed_lines() {
    std::vector<Cell> line;
    for (int i = 0; i < 12; ++i) {
        auto part = ascii("word ", style(i), static_cast<std::uint16_t>(i % 2));
        line.insert(line.end(), part.begin(), part.end());
    }
    for (std::int32_t w = 1; w <= 25; ++w) {
        for (std::uint64_t ev = 0; ev < 8; ++ev) {
            for (std::uint64_t drop = 0; drop < 4; ++drop) {
                LineLog a, b;
                b.set_packing(false);
                for (LineLog *l : {&a, &b}) {
                    l->set_width(w);
                    l->push_owned(line.data(), static_cast<std::uint32_t>(line.size()), false);
                    l->push_owned(line.data() + 3, static_cast<std::uint32_t>(line.size() - 3), false);
                    l->evict_rows(ev);
                    l->drop_back_rows(drop);
                }
                if (!same(a, b, "cut", static_cast<unsigned>(w))) return;
                for (std::int32_t w2 = 1; w2 <= 31; w2 += 3) {   // settle_head at w, then re-read
                    a.set_width(w2);
                    b.set_width(w2);
                    if (!same(a, b, "cut+rewidth", static_cast<unsigned>(w))) return;
                }
                std::vector<std::pair<std::uint64_t, std::uint32_t>> ma, mb;
                a.recut(ma);
                b.recut(mb);
                if (ma != mb || !same(a, b, "cut+recut", static_cast<unsigned>(w))) { ++failures; return; }
            }
        }
    }
    // recut trims a closed line's trailing blanks: packed lines too
    auto blanks = ascii("tail   ");
    blanks.push_back(Cell{});
    blanks.push_back(Cell{});
    LineLog a, b;
    b.set_packing(false);
    for (LineLog *l : {&a, &b}) {
        l->set_width(4);
        l->push_owned(blanks.data(), static_cast<std::uint32_t>(blanks.size()), false);
        l->push_owned(blanks.data(), static_cast<std::uint32_t>(blanks.size()), true);
    }
    std::vector<std::pair<std::uint64_t, std::uint32_t>> ma, mb;
    a.recut(ma);
    b.recut(mb);
    expect(ma == mb, "recut map on packed lines");
    (void)same(a, b, "recut trims", 0);
}

/// Many evicted lines: the arenas compact, the content survives, the
/// storage stays bounded -- and the pen table with it (a long session
/// writing ever-new true colours must not fill it for good).
void compaction() {
    LineLog a, b;
    b.set_packing(false);
    for (LineLog *l : {&a, &b}) l->set_width(40);
    std::size_t peak = 0, raw_peak = 0;
    for (int i = 0; i < 100000; ++i) {
        char text[64];
        std::snprintf(text, sizeof text, "line %d of the build log, some text", i);
        Pen p;
        p.fg = TrueColor{toe::Rgb{static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(i >> 8), static_cast<std::uint8_t>(i >> 16)}};
        auto c = ascii(text, p);
        auto d = ascii(" ok", Pen{}, static_cast<std::uint16_t>(i % 5));
        c.insert(c.end(), d.begin(), d.end());
        for (LineLog *l : {&a, &b}) {
            l->push_owned(c.data(), static_cast<std::uint32_t>(c.size()), false);
            if (l->rows() > 1500) l->evict_rows(l->rows() - 1500);   // the cap
        }
        peak = std::max(peak, a.bytes_used());
        raw_peak = std::max(raw_peak, b.bytes_used());
        if (i % 19999 == 0 && !same(a, b, "compaction", static_cast<unsigned>(i))) return;
    }
    (void)same(a, b, "compaction", 0);
    std::printf("linelog: capped log, 100000 lines in fresh pens: packed peak %zu B, end %zu B; raw peak %zu B, end %zu B\n",
                peak, a.bytes_used(), raw_peak, b.bytes_used());
    // (dead runs, bytes and pens linger until half the arena: up to ~2x live)
    expect(peak < raw_peak / 2, "compaction keeps a capped packed log small");
    // 100000 pens went through a 65536-entry table: collected, the newest
    // lines still pack
    expect(a.bytes_used() < b.bytes_used() / 4, "the pen table is garbage-collected");

    // 70000 distinct pens, no eviction: past 65536 lines go raw, and read
    // back the same
    LineLog c, d;
    d.set_packing(false);
    for (LineLog *l : {&c, &d}) l->set_width(16);
    for (int i = 0; i < 70000; ++i) {
        Pen p;
        p.bg = TrueColor{toe::Rgb{static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(i >> 8), static_cast<std::uint8_t>(i >> 16)}};
        auto t = ascii("pen", p);
        for (LineLog *l : {&c, &d}) l->push_owned(t.data(), 3, false);
    }
    (void)same(c, d, "pen table full", 0);
    std::printf("linelog: pen table full: packed %zu B, raw %zu B\n", c.bytes_used(), d.bytes_used());
}

/// The point of it all: 10k lines of 60-column text in two styles.
void memory() {
    LineLog packed, raw;
    raw.set_packing(false);
    std::mt19937_64 rng(7);
    for (int i = 0; i < 10000; ++i) {
        std::vector<Cell> line(60);
        for (int j = 0; j < 60; ++j) {
            line[static_cast<std::size_t>(j)].cp = U'a' + static_cast<char32_t>(rng() % 26);
            if (j < 12) line[static_cast<std::size_t>(j)].pen = style(1);
        }
        packed.push_owned(line.data(), 60, false);
        raw.push_owned(line.data(), 60, false);
    }
    packed.set_width(80);
    raw.set_width(80);
    (void)same(packed, raw, "memory", 0);
    std::printf("linelog: 10000 x 60-cell lines, 2 pens: packed %zu B, raw %zu B\n", packed.bytes_used(), raw.bytes_used());
    expect(packed.bytes_used() < 1500 * 1000, "10k packed lines under 1.5 MB");
}

}  // namespace

int main() {
    which_pack();
    extend_in_place();
    cut_packed_lines();
    compaction();
    memory();
    differential();
    for (unsigned seed = 1; seed <= 400; ++seed) {
        std::mt19937_64 rng(seed * 0x9E3779B97F4A7C15ull);
        LineLog log;
        Ref ref;
        std::vector<std::shared_ptr<LineLog::Frozen>> keep;
        const int n = 1 + static_cast<int>(rng() % 40);
        log.set_width(1 + static_cast<int>(rng() % 40));
        for (int i = 0; i < n; ++i) {
            auto line = rnd_line(rng);
            const bool last = i + 1 == n;
            const bool open = last && rng() % 3 == 0;
            if (rng() % 2) {
                log.push_owned(line.data(), static_cast<std::uint32_t>(line.size()), open);
            } else {
                const std::int32_t cols = 1 + static_cast<int>(rng() % 30);
                const std::size_t rows = line.empty() ? 1 : (line.size() + static_cast<std::size_t>(cols) - 1) / static_cast<std::size_t>(cols);
                const std::size_t cap = rows + rng() % 5;
                push_frozen(log, line, cols, cap, static_cast<std::size_t>(rng() % cap), open, keep);
            }
            ref.lines.push_back(std::move(line));
            ref.open = open;
        }
        for (std::int32_t w = 1; w <= 40; ++w) {
            log.set_width(w);
            check(log, ref, w, "read", seed);
        }
        if (log.open() && rng() % 2) {   // extend the open line
            auto more = rnd_line(rng);
            const bool still = rng() % 2;
            log.extend_open(more.data(), static_cast<std::uint32_t>(more.size()), still);
            ref.lines.back().insert(ref.lines.back().end(), more.begin(), more.end());
            ref.open = still;
            for (std::int32_t w = 1; w <= 40; w += 3) { log.set_width(w); check(log, ref, w, "extend_open", seed); }
        }
        // eviction at some width: the reference drops the same rows
        {
            const std::int32_t w = 1 + static_cast<int>(rng() % 40);
            log.set_width(w);
            auto rows = ref_rows(ref, w);
            const std::uint64_t ev = rows.empty() ? 0 : rng() % (rows.size() + 1);
            log.evict_rows(ev);
            // the reference: drop whole lines, then cut the front line's head
            std::uint64_t left = ev;
            while (left > 0 && !ref.lines.empty()) {
                auto &ln = ref.lines.front();
                const auto len = static_cast<std::uint32_t>(ln.size());
                std::uint32_t at = 0, r = 0;
                std::vector<std::uint32_t> offs;
                do { offs.push_back(at); at += LineLog::take_at([&](std::uint32_t i) -> const Cell & { return ln[i]; }, len, at, w); ++r; } while (at < len);
                if (left >= r) { left -= r; ref.lines.erase(ref.lines.begin()); if (ref.lines.empty()) ref.open = false; continue; }
                ln.erase(ln.begin(), ln.begin() + offs[left]);
                left = 0;
            }
            check(log, ref, w, "evict", seed);
            for (std::int32_t w2 = 1; w2 <= 40; w2 += 5) { log.set_width(w2); check(log, ref, w2, "evict+rewidth", seed); }
        }
        // drop_back_rows at some width
        {
            const std::int32_t w = 1 + static_cast<int>(rng() % 40);
            log.set_width(w);
            auto rows = ref_rows(ref, w);
            const std::uint64_t d = rows.empty() ? 0 : rng() % (rows.size() + 1);
            log.drop_back_rows(d);
            std::uint64_t left = d;
            while (left > 0 && !ref.lines.empty()) {
                auto &ln = ref.lines.back();
                const auto len = static_cast<std::uint32_t>(ln.size());
                std::uint32_t at = 0, r = 0;
                std::vector<std::uint32_t> offs;
                do { offs.push_back(at); at += LineLog::take_at([&](std::uint32_t i) -> const Cell & { return ln[i]; }, len, at, w); ++r; } while (at < len);
                if (left >= r) { left -= r; ref.lines.pop_back(); ref.open = false; continue; }
                ln.resize(offs[r - left]);
                ref.open = true;
                left = 0;
            }
            check(log, ref, w, "drop_back", seed);
            for (std::int32_t w2 = 1; w2 <= 40; w2 += 7) { log.set_width(w2); check(log, ref, w2, "drop_back+rewidth", seed); }
        }
        if (log.open()) {
            std::vector<Cell> got;
            (void)log.take_open(got);
            if (got != ref.lines.back()) { std::printf("FAIL take_open seed %u\n", seed); ++failures; }
            ref.lines.pop_back();
            ref.open = false;
            log.set_width(13);
            check(log, ref, 13, "take_open", seed);
        }
        if (failures > 8) break;
    }
    std::printf(failures ? "linelog: %d FAILURES\n" : "linelog: PASS\n", failures);
    return failures ? 1 : 0;
}
