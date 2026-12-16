// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Spilling history from the row ring into the line log (Screen::
// spill_history) is a storage decision, never a behaviour: a screen that
// spills often (a spare of a few rows) must read back exactly as one that
// keeps all its history in the ring -- every absolute row's cells, its soft
// flag, the history size, the cursor, the scroll position -- through
// floods, wraps, wide glyphs, links, colours, erases, regions, the
// alternate screen, scrollback clears, viewport scrolling and resizes.

#include "toe/term/update.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>

using namespace toe;

namespace {

int failures = 0;

void utf8(std::string &o, char32_t c) {
    if (c < 0x80) o += static_cast<char>(c);
    else if (c < 0x800) { o += static_cast<char>(0xC0 | (c >> 6)); o += static_cast<char>(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) {
        o += static_cast<char>(0xE0 | (c >> 12));
        o += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        o += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        o += static_cast<char>(0xF0 | (c >> 18));
        o += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        o += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        o += static_cast<char>(0x80 | (c & 0x3F));
    }
}

std::string chunk(std::mt19937 &rng, int cols, int rows) {
    static constexpr char32_t kWide[] = {U'漢', U'字', U'\U0001F600', U'中', U'\uFF21'};
    static constexpr char32_t kMark[] = {U'\u0301', U'\uFE0F', U'\u200D'};
    std::string s;
    const int tokens = 1 + static_cast<int>(rng() % 30);
    for (int t = 0; t < tokens; ++t) {
        const int k = static_cast<int>(rng() % 100);
        if (k < 30) {
            const int n = static_cast<int>(rng() % (2 * cols + 3));
            for (int i = 0; i < n; ++i) s += static_cast<char>('a' + rng() % 26);
        } else if (k < 42) {
            s += (rng() % 4 == 0) ? "\n" : "\r\n";
        } else if (k < 48) {
            const int n = 1 + static_cast<int>(rng() % 6);
            for (int i = 0; i < n; ++i) utf8(s, kWide[rng() % std::size(kWide)]);
        } else if (k < 50) {
            utf8(s, U'e');
            utf8(s, kMark[rng() % std::size(kMark)]);
        } else if (k < 56) {
            s += "\x1b[" + std::to_string(31 + rng() % 7) + ";" + std::to_string(41 + rng() % 8) + "m";
        } else if (k < 59) {
            s += "\x1b[0m";
        } else if (k < 62) {
            s += (rng() % 2) ? "\x1b]8;;https://x.test/\x1b\\ link \x1b]8;;\x1b\\" : "\x1b]8;id=a;u\x1b\\ ";
        } else if (k < 66) {
            s += "\x1b[" + std::to_string(rng() % 3) + "K";   // EL
        } else if (k < 68) {
            s += "\x1b[" + std::to_string(rng() % 3) + "J";   // ED 0/1/2
        } else if (k < 72) {
            s += "\x1b[" + std::to_string(1 + rng() % rows) + ";" + std::to_string(1 + rng() % cols) + "H";
        } else if (k < 74) {
            s += "\x1b[" + std::to_string(1 + rng() % 3) + "S";   // SU
        } else if (k < 76) {   // a region, sometimes top-anchored
            const int top = (rng() % 2) ? 1 : 1 + static_cast<int>(rng() % rows);
            const int bot = top + static_cast<int>(rng() % (rows - top + 1));
            s += "\x1b[" + std::to_string(top) + ";" + std::to_string(bot) + "r";
        } else if (k < 78) {
            s += "\x1b[r";
        } else if (k < 79) {
            s += (rng() % 2) ? "\x1b[?1049h" : "\x1b[?1049l";
        } else if (k < 80) {
            s += "\x1b[3J";   // clear scrollback
        } else if (k < 81) {
            s += (rng() % 2) ? "\x1b[4h" : "\x1b[4l";
        } else if (k < 82) {
            s += (rng() % 2) ? "\x1b[?7l" : "\x1b[?7h";
        } else if (k < 84) {
            s += "\x1b[" + std::to_string(1 + rng() % 4) + "L";   // IL
        } else if (k < 86) {
            s += "\x1b[" + std::to_string(1 + rng() % 4) + "M";   // DL
        } else if (k < 88) {
            s += "\x1bM";   // RI
        } else {
            for (int i = 0; i < 8; ++i) s += "line " + std::to_string(rng() % 1000) + "\r\n";   // a flood
        }
    }
    return s;
}

bool same(const term::Model &a, const term::Model &b, std::string &why);

// SPILL_TRACE=<seed>: a screen (and, on the alternate one, its parked
// primary brought back) row by row: 's' marks a soft row, '*' a coloured
// cell, '~' a linked one.
void dump_one(const char *what, const term::Model &m) {
    const auto &S = m.screen;
    std::printf("  %s: hist %d cur %d,%d off %d alt %d ring %zu\n", what, S.history_rows(), S.cursor().row.get(),
                S.cursor().col.get(), S.scroll_offset(), int(S.on_alt_screen()), S.ring_history_capacity());
    for (std::int64_t r = 0; r < S.total_rows(); ++r) {
        std::string t;
        for (const term::Cell &c : S.abs_row_cells(r)) {
            t += c.width == 0 ? '_' : (c.cp >= 0x20 && c.cp < 0x7f) ? static_cast<char>(c.cp) : '#';
            t += c.pen.bg.index() ? '*' : c.link ? '~' : ' ';
        }
        std::printf("   %3lld%c|%s|\n", static_cast<long long>(r), S.wrapped_abs(r) ? 's' : ' ', t.c_str());
    }
}

void dump(const char *what, const term::Model &m) {
    dump_one(what, m);
    if (!m.screen.on_alt_screen()) return;
    term::Model p = m;
    (void)term::feed_output(p, "\x1b[?1049l");
    dump_one("  primary", p);
}

// On the alternate screen the primary (and its history) is parked where no
// accessor reaches: compare copies that came back to it as well.
bool same_both(const term::Model &a, const term::Model &b, std::string &why) {
    if (!same(a, b, why)) return false;
    if (!a.screen.on_alt_screen()) return true;
    term::Model pa = a, pb = b;
    (void)term::feed_output(pa, "\x1b[?1049l");
    (void)term::feed_output(pb, "\x1b[?1049l");
    if (same(pa, pb, why)) return true;
    why = "parked primary: " + why;
    return false;
}

bool same(const term::Model &a, const term::Model &b, std::string &why) {
    const auto &A = a.screen, &B = b.screen;
    if (A.cursor().row.get() != B.cursor().row.get() || A.cursor().col.get() != B.cursor().col.get()) {
        why = "cursor";
        return false;
    }
    if (A.history_rows() != B.history_rows()) {
        why = "history " + std::to_string(A.history_rows()) + " vs " + std::to_string(B.history_rows());
        return false;
    }
    if (A.scroll_offset() != B.scroll_offset()) { why = "scroll offset"; return false; }
    for (std::int64_t r = 0; r < A.total_rows(); ++r) {
        const auto ra = A.abs_row_cells(r), rb = B.abs_row_cells(r);
        if (ra.size() != rb.size()) { why = "row width, abs " + std::to_string(r); return false; }
        if (A.wrapped_abs(r) != B.wrapped_abs(r)) { why = "soft flag, abs " + std::to_string(r); return false; }
        for (std::size_t c = 0; c < ra.size(); ++c) {
            const term::Cell &x = ra[c], &y = rb[c];
            if (x.cp != y.cp || !(x.pen == y.pen) || x.width != y.width || x.link != y.link ||
                A.marks_of(x) != B.marks_of(y)) {
                why = "cell abs " + std::to_string(r) + "," + std::to_string(c) + " of " +
                      std::to_string(A.total_rows()) + ": U+" + std::to_string(x.cp) + "/w" + std::to_string(x.width) +
                      "/l" + std::to_string(x.link) + "/bg" + std::to_string(x.pen.bg.index()) + " vs U+" + std::to_string(y.cp) + "/w" +
                      std::to_string(y.width) + "/l" + std::to_string(y.link) + "/bg" + std::to_string(y.pen.bg.index());
                return false;
            }
        }
    }
    for (std::int32_t r = 0; r < A.size().rows; ++r) {   // the viewport, as a renderer reads it
        const auto ra = A.row(Row{r}), rb = B.row(Row{r});
        for (std::size_t c = 0; c < ra.size(); ++c)
            if (!(ra[c] == rb[c])) { why = "viewport row " + std::to_string(r); return false; }
    }
    return true;
}

} // namespace

int main() {
    int cases = 0, checks = 0;
    const std::uint32_t nseeds = std::getenv("SPILL_SEEDS") ? static_cast<std::uint32_t>(std::atoi(std::getenv("SPILL_SEEDS"))) : 400;
    for (std::uint32_t seed = 1; seed <= nseeds; ++seed) {
        std::mt19937 rng(seed);
        int cols = 3 + static_cast<int>(rng() % 40), rows = 2 + static_cast<int>(rng() % 10);
        term::Config cfg;
        cfg.scrollback_lines = 20 + static_cast<int>(rng() % 300);
        term::Model spill{cfg, Extent{cols, rows}}, keep{cfg, Extent{cols, rows}};
        spill.screen.set_history_spill(true, 1 + rng() % 12, rng() % 4 != 0);
        keep.screen.set_history_spill(false);
        ++cases;
        bool ok = true;
        for (int step = 0; step < 120 && ok; ++step) {
            const std::uint32_t what = rng() % 100;
            const bool trace = std::getenv("SPILL_TRACE") && seed == static_cast<std::uint32_t>(std::atoi(std::getenv("SPILL_TRACE")));
            if (what < 4) {   // a resize
                cols = 3 + static_cast<int>(rng() % 40);
                rows = 2 + static_cast<int>(rng() % 10);
                if (trace) std::printf("step %d: resize %dx%d\n", step, cols, rows);
                term::resize(spill, Extent{cols, rows});
                term::resize(keep, Extent{cols, rows});
                if (trace) { dump("spill resized", spill); dump("keep resized", keep); }
            } else if (what < 8) {   // read history
                const auto d = static_cast<std::int32_t>(rng() % 40) - 15;
                if (trace) std::printf("step %d: scroll %d\n", step, d);
                spill.screen.scroll(d);
                keep.screen.scroll(d);
            } else {
                const std::string s = chunk(rng, cols, rows);
                if (trace) {
                    std::string e;
                    for (const char ch : s) {
                        if (ch == '\x1b') e += "\\e";
                        else if (ch == '\n') e += "\\n";
                        else if (ch == '\r') e += "\\r";
                        else e += ch;
                    }
                    std::printf("step %d: hist %d/%d  %s\n", step, spill.screen.history_rows(), keep.screen.history_rows(), e.c_str());
                }
                const term::Model spill0 = spill, keep0 = keep;
                (void)term::feed_output(spill, s);
                (void)term::feed_output(keep, s);
                std::string why0;
                if (trace && !same_both(spill, keep, why0)) {
                    term::Model a = spill0, b = keep0;
                    for (std::size_t i = 0; i < s.size(); ++i) {
                        const term::Model a0 = a, b0 = b;
                        (void)term::feed_output(a, std::string_view{s}.substr(i, 1));
                        (void)term::feed_output(b, std::string_view{s}.substr(i, 1));
                        if (!same_both(a, b, why0)) {
                            std::printf("  first diverges at byte %zu (0x%02x)  (%s)\n", i,
                                        static_cast<unsigned>(static_cast<unsigned char>(s[i])), why0.c_str());
                            dump("spill before", a0);
                            dump("keep before", b0);
                            dump("spill after", a);
                            dump("keep after", b);
                            break;
                        }
                    }
                }
            }
            std::string why;
            ++checks;
            if (!same_both(spill, keep, why)) {
                if (trace) {
                    for (const term::Model *m : {&spill, &keep}) {
                        std::printf("%s hist %d log? total %lld\n", m == &spill ? "SPILL" : "KEEP", m->screen.history_rows(),
                                    static_cast<long long>(m->screen.total_rows()));
                        for (std::int64_t r = 0; r < m->screen.total_rows(); ++r) {
                            std::string t;
                            for (const auto &c : m->screen.abs_row_cells(r)) {
                                t += c.width == 0 ? '_' : c.cp < 0x80 ? static_cast<char>(c.cp) : '#';
                                t += c.pen.bg.index() ? '*' : c.link ? '~' : ' ';
                            }
                            std::printf("%3lld%c|%s|\n", static_cast<long long>(r), m->screen.wrapped_abs(r) ? 's' : ' ', t.c_str());
                        }
                    }
                }
                std::printf("FAIL seed %u step %d (%dx%d, cap %d): %s\n", seed, step, cols, rows,
                            cfg.scrollback_lines, why.c_str());
                ok = false;
                if (++failures > 8) return 1;
            }
        }
    }
    if (failures) return 1;
    // Narrow output grows the ring to the whole cap, wide output shrinks it
    // back (spilling): phases of each, with resizes, viewport reading and
    // the alternate screen between, must read back as the unspilled screen.
    {
        term::Config cfg;
        cfg.scrollback_lines = 300;
        term::Model spill{cfg, Extent{60, 8}}, keep{cfg, Extent{60, 8}};
        keep.screen.set_history_spill(false);
        bool grew = false, shrank = false;
        std::mt19937 rng(99);
        for (int phase = 0; phase < 12; ++phase) {
            std::string s;
            const bool narrow = phase % 2 == 0;
            for (int i = 0; i < 1500; ++i) {
                if (narrow) s += (i % 7 == 0) ? "yy\r\n" : "y\r\n";
                else s += std::string(40 + rng() % 20, static_cast<char>('a' + i % 26)) + "\r\n";
            }
            if (phase == 5) s += "\x1b[?1049hfull screen\r\n\x1b[?1049l";
            (void)term::feed_output(spill, s);
            (void)term::feed_output(keep, s);
            const std::size_t cap = spill.screen.ring_history_capacity();
            grew = grew || cap >= 300;
            shrank = shrank || (grew && cap < 300);
            if (phase == 7) {
                term::resize(spill, Extent{50, 9});
                term::resize(keep, Extent{50, 9});
            }
            if (phase == 9) {
                spill.screen.scroll(120);
                keep.screen.scroll(120);
            }
            std::string why;
            ++checks;
            if (!same_both(spill, keep, why)) {
                std::printf("FAIL narrow/wide phase %d (ring %zu): %s\n", phase, cap, why.c_str());
                return 1;
            }
        }
        if (!grew || !shrank) {
            std::printf("FAIL the ring should grow for narrow output and shrink for wide (grew %d, shrank %d)\n", grew, shrank);
            return 1;
        }
    }
    std::printf("spill: %d sessions, %d checks, spilling == keeping in the ring\n", cases, checks);
    return 0;
}
