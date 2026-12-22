// SPDX-License-Identifier: MIT
//
// An inline program's live region (Config::crop_live_region_on_resize): a
// program that redraws rows in place -- a spinner, a progress list, an
// agent's input box and status bar -- climbs over its last frame and draws
// the next. Rewrapped by a narrowing resize, each of its full-width rows
// became two; its SIGWINCH redraw climbed the rows IT drew and every step of
// a drag left the rest behind as stale copies (81 rows over one drag here).
// Cropped, they keep their count, and the redraw lands. Text that was only
// streamed (or followed a cleared screen) still rewraps: nothing is lost.

#include "toe/term/update.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace toe;

static int failures = 0;
static void ck(bool ok, const char *n) { std::printf(ok ? "ok   %s\n" : "FAIL %s\n", n); if (!ok) ++failures; }

namespace {

// H full-width rows, redrawn by "up to the top, erase below" (ed) or "erase a
// line, up one" per row (ink, as Ink and friends do), the cursor parked
// `park` rows up after each frame (an input caret).
struct Tui {
    int w = 120, H = 6, drawn = 0, tick = 0, park = 0;
    bool ink = false;
    static std::string up(int n) { return n > 0 ? "\x1b[" + std::to_string(n) + "A" : ""; }
    std::string erase() {
        std::string s;
        if (!drawn) return s;
        if (park > 0) s += "\x1b[" + std::to_string(park) + "B";
        s += "\r";
        if (ink) {
            for (int r = 0; r < drawn; ++r) { s += "\x1b[2K"; if (r + 1 < drawn) s += "\x1b[1A"; }
            s += "\x1b[G";
        } else {
            s += up(drawn - 1) + "\x1b[J";
        }
        drawn = 0;
        return s;
    }
    std::string draw() {
        std::string s;
        for (int r = 0; r < H; ++r) {
            std::string t = "LIVE" + std::to_string(r) + " tick " + std::to_string(tick) + " ";
            while (static_cast<int>(t.size()) < w) t += r % 2 ? '-' : '=';
            t.resize(static_cast<std::size_t>(w));
            s += "\x1b[48;5;236m" + t + "\x1b[0m";
            if (r + 1 < H) s += "\r\n";
        }
        drawn = H;
        ++tick;
        return s + up(park);
    }
    std::string frame() { return erase() + draw(); }
    std::string line(int i) { return erase() + "transcript line " + std::to_string(i) + "\r\n" + draw(); }
};

// rows that look like a live row (or a wrapped piece of one), anywhere
int live_rows(const term::Model &m) {
    int n = 0;
    const auto &s = m.screen;
    for (std::int64_t r = 0; r < s.total_rows(); ++r) {
        const auto row = s.abs_row_cells(r);
        if (row.size() >= 4 && row[0].cp == U'L' && row[1].cp == U'I' && row[2].cp == U'V' && row[3].cp == U'E') ++n;
        else if (!row.empty() && (row[0].cp == U'=' || row[0].cp == U'-')) ++n;
    }
    return n;
}

std::string all_text(const term::Model &m) {
    std::string out;
    const auto &s = m.screen;
    for (std::int64_t r = 0; r < s.total_rows(); ++r) {
        for (const auto &c : s.abs_row_cells(r)) out += c.cp < 0x80 ? static_cast<char>(c.cp) : '?';
        if (!s.abs_row_cells(r).empty()) out += '\n';
    }
    return out;
}

int drag(bool ink, int park, bool crop) {
    term::Config cfg;
    cfg.scrollback_lines = 1000;
    cfg.crop_live_region_on_resize = crop;
    term::Model m{cfg, Extent{120, 30}};
    Tui t;
    t.ink = ink;
    t.park = park;
    for (int i = 0; i < 40; ++i) (void)term::feed_output(m, t.line(i));
    std::vector<int> widths;
    for (int w = 120; w >= 60; w -= 3) widths.push_back(w);
    for (int w = 60; w <= 100; w += 3) widths.push_back(w);
    int i = 40;
    for (int w : widths) {
        term::resize(m, Extent{w, 30});
        t.w = w;
        (void)term::feed_output(m, t.frame());   // SIGWINCH: the program redraws
        (void)term::feed_output(m, t.line(i++));
    }
    return live_rows(m) - t.H;
}

}  // namespace

int main() {
    for (const bool ink : {false, true})
        for (const int park : {0, 2}) {
            char name[160];
            const int stale = drag(ink, park, true);
            std::snprintf(name, sizeof name, "a dragged window leaves no stale rows of a live region (%s, caret %d up): %d", ink ? "ink" : "erase below", park, stale);
            ck(stale == 0, name);
        }
    ck(drag(false, 0, false) > 0, "(rewrapped instead, the same drag leaves stale rows: the test can see them)");

    {   // streamed text after a climb rewraps: nothing cut
        term::Config cfg;
        term::Model m{cfg, Extent{100, 20}};
        const std::string longl(90, 'x');
        (void)term::feed_output(m, "first\r\n\x1b[1Aagain\r\n");   // one climb, then a stream
        for (int i = 0; i < 6; ++i) (void)term::feed_output(m, longl + std::to_string(i) + "\r\n");
        term::resize(m, Extent{50, 20});
        const std::string text = all_text(m);
        std::size_t xs = 0;
        for (char c : text) xs += c == 'x' ? 1 : 0;
        ck(xs == 6 * 90, "text streamed after a climb rewraps on a narrowing resize (every cell kept)");
    }
    {   // a cleared screen, then text: rewrapped, not cropped
        term::Config cfg;
        term::Model m{cfg, Extent{100, 20}};
        (void)term::feed_output(m, "\r\n\r\n\r\n\r\n\r\n\x1b[H\x1b[2J");
        const std::string longl(90, 'y');
        for (int i = 0; i < 3; ++i) (void)term::feed_output(m, longl + "\r\n");
        term::resize(m, Extent{50, 20});
        const std::string text = all_text(m);
        std::size_t ys = 0;
        for (char c : text) ys += c == 'y' ? 1 : 0;
        ck(ys == 3 * 90, "after `clear`, text rewraps on a narrowing resize (every cell kept)");
    }
    {   // the live region cropped: each of its rows keeps its row
        term::Config cfg;
        term::Model m{cfg, Extent{100, 20}};
        Tui t;
        t.w = 100;
        t.H = 4;
        (void)term::feed_output(m, t.line(0));
        (void)term::feed_output(m, t.frame());
        const std::int32_t row0 = m.screen.cursor().row.get();
        term::resize(m, Extent{60, 20});
        ck(m.screen.cursor().row.get() == row0, "a cropped region keeps the cursor on its row");
        ck(live_rows(m) == t.H, "a cropped region keeps its row count");
    }
    {   // the alternate screen is not tracked (it is cropped anyway)
        term::Config cfg;
        term::Model m{cfg, Extent{100, 20}};
        (void)term::feed_output(m, "\x1b[?1049h\x1b[5;1Hx\x1b[2Ay");
        ck(m.live.last.top < 0, "the alternate screen leaves no live region");
    }
    std::printf(failures ? "\nlive region: %d FAILURES\n" : "\nlive region: PASS\n", failures);
    return failures ? 1 : 0;
}
