// SPDX-License-Identifier: MIT
//
// pack_test -- unpack(pack(A)) is A, without the parser.
//
// Every case feeds a stream into A, packs it, unpacks into a fresh B and
// compares them: every history row and grid row, cell by cell (glyph, width,
// pen, marks, link target), the soft wraps, the cursor, the modes, the title.
// Then both are resized to other widths -- a pack rebuilds history as logical
// lines, and a reflow is where a wrongly joined line would show. Also: a pack
// assembled row by row (pack_begin / pack_row / pack_end) is byte for byte
// pack(), a damaged pack is refused cleanly, and how fast it is next to
// painting and parsing.

#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <string_view>

#include "toe/term/pack.hpp"
#include "toe/term/paint.hpp"
#include "toe/term/snapshot.hpp"
#include "toe/term/update.hpp"

using namespace toe;

namespace {

int failures = 0;
int reflowed = 0, roundtrips = 0;  // (how many cases the reflow checks covered)

void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

term::Model model(int cols, int rows, int history = 1000) {
    term::Config cfg;
    cfg.scrollback_lines = history;
    return term::Model{cfg, Extent{cols, rows}};
}

std::string modes(const term::Screen &s) {
    std::string m;
    term::paint_modes(m, s);
    term::paint_cursor_state(m, s);
    return m;
}

// Every row of a and b, cursor, modes, title.
bool same(const term::Model &a, const term::Model &b, const char *what) {
    const term::Screen &x = a.screen, &y = b.screen;
    if (x.size() != y.size() || x.history_rows() != y.history_rows() || x.on_alt_screen() != y.on_alt_screen()) {
        std::printf("FAIL %s: shape %dx%d+%d%s vs %dx%d+%d%s\n", what, x.size().cols, x.size().rows, x.history_rows(),
                    x.on_alt_screen() ? " alt" : "", y.size().cols, y.size().rows, y.history_rows(), y.on_alt_screen() ? " alt" : "");
        ++failures;
        return false;
    }
    const std::int64_t n = x.history_rows() + x.size().rows;
    for (std::int64_t r = 0; r < n; ++r) {
        const auto ra = x.abs_row_cells(r), rb = y.abs_row_cells(r);
        for (std::size_t c = 0; c < ra.size() && c < rb.size(); ++c) {
            const term::Cell &p = ra[c], &q = rb[c];
            const bool ok = p.cp == q.cp && p.width == q.width && p.pen == q.pen && x.marks_of(p) == y.marks_of(q) &&
                            x.link_uri(p.link) == y.link_uri(q.link);
            if (!ok) {
                std::printf("FAIL %s: row %lld col %zu: U+%04X w%d vs U+%04X w%d%s%s%s\n", what, static_cast<long long>(r), c,
                            static_cast<unsigned>(p.cp), p.width, static_cast<unsigned>(q.cp), q.width, p.pen == q.pen ? "" : " (pen)",
                            x.link_uri(p.link) == y.link_uri(q.link) ? "" : " (link)", x.marks_of(p) == y.marks_of(q) ? "" : " (marks)");
                ++failures;
                return false;
            }
        }
        // (the grid's last row has no next to wrap into: its flag is the program's
        // business; a soft row whose next is empty can't be one logical line
        // with it -- a history line is never a row longer than its cells -- so
        // it comes back hard, the rows and cells all the same)
        const auto blank_row = [&](std::int64_t k) {
            for (const auto &c : x.abs_row_cells(k)) if (!c.blank()) return false;
            return true;
        };
        if (r < n - 1 && x.wrapped_abs(r) != y.wrapped_abs(r) && !(x.wrapped_abs(r) && r < x.history_rows() && blank_row(r + 1))) {
            std::printf("FAIL %s: row %lld soft wrap %d vs %d\n", what, static_cast<long long>(r), x.wrapped_abs(r), y.wrapped_abs(r));
            for (std::int64_t k = std::max<std::int64_t>(0, r - 2); k <= std::min<std::int64_t>(n - 1, r + 2); ++k) {
                std::string tx, ty;
                for (const auto &c : x.abs_row_cells(k)) tx += c.cp < 0x80 && c.cp >= 0x20 ? static_cast<char>(c.cp) : '?';
                for (const auto &c : y.abs_row_cells(k)) ty += c.cp < 0x80 && c.cp >= 0x20 ? static_cast<char>(c.cp) : '?';
                std::printf("  %lld%s  a[%s]%d  b[%s]%d\n", static_cast<long long>(k), k < x.history_rows() ? "h" : "g", tx.c_str(),
                            x.wrapped_abs(k), ty.c_str(), y.wrapped_abs(k));
            }
            ++failures;
            return false;
        }
    }
    if (modes(x) != modes(y) || a.title != b.title || a.working_dir != b.working_dir) {
        std::printf("FAIL %s: modes, cursor, title or working dir differ\n", what);
        ++failures;
        return false;
    }
    return true;
}

void roundtrip(std::string_view in, const char *what, int cols, int rows, int history = 1000) {
    term::Model a = model(cols, rows, history);
    (void)term::feed_output(a, in);
    const std::string p = term::pack(a);
    term::Model b = model(cols, rows, history);
    check(term::unpack(b, p), what);
    if (!same(a, b, what)) return;
    // the lines it rebuilt reflow as the originals do -- unless a history row
    // soft-wraps into an empty one: no logical line is that (the text rebuild
    // ends it hard too, so a reflow differs by that row either way)
    bool soft_into_empty = false;
    for (std::int64_t k = 0; k + 1 < a.screen.history_rows(); ++k) {
        if (!a.screen.wrapped_abs(k)) continue;
        bool empty = true;
        for (const auto &c : a.screen.abs_row_cells(k + 1)) empty = empty && c.blank();
        soft_into_empty = soft_into_empty || empty;
    }
    ++roundtrips;
    reflowed += !soft_into_empty;
    for (const int w : {cols / 2 + 1, cols + 7, cols * 2}) {
        if (soft_into_empty) break;
        term::Model ra = a, rb = b;
        term::resize(ra, Extent{w, rows});
        term::resize(rb, Extent{w, rows});
        char at[96];
        std::snprintf(at, sizeof at, "%s, then resized to %d columns", what, w);
        if (!same(ra, rb, at)) {
            // the rows as they were, and how each would be cut
            const term::Screen &x = a.screen;
            for (std::int64_t k = 0; k < x.history_rows() + x.size().rows; ++k) {
                std::string t;
                for (const auto &c : x.abs_row_cells(k)) t += c.width == 0 ? '_' : c.width == 2 ? 'W' : c.cp < 0x80 && c.cp > 0x20 ? static_cast<char>(c.cp) : c.blank() ? '.' : '?';
                std::printf("  %3lld%s [%s] %d\n", static_cast<long long>(k), k < x.history_rows() ? "h" : "g", t.c_str(), x.wrapped_abs(k));
            }
            return;
        }
    }
    // into a model of another size: it's reflowed to it, as the packed one would be
    if (!soft_into_empty) {
        term::Model ra = a, rb = model(cols + 5, rows + 2, history);
        term::resize(ra, Extent{cols + 5, rows + 2});
        check(term::unpack(rb, p), what);
        char at[96];
        std::snprintf(at, sizeof at, "%s, unpacked into a bigger terminal", what);
        same(ra, rb, at);
    }
}

void test_cases() {
    roundtrip("hello", "a word", 20, 4);
    std::string many;
    for (int i = 0; i < 300; ++i) many += "line " + std::to_string(i) + "\r\n";
    roundtrip(many + "$ ", "history, then a prompt", 30, 6);
    roundtrip(many, "more history than the cap", 30, 6, 100);
    std::string longs;
    for (int i = 0; i < 40; ++i) longs += std::string(static_cast<std::size_t>(17 + i * 3), static_cast<char>('a' + i % 26)) + "\r\n";
    roundtrip(longs, "soft-wrapped lines, in history and on screen", 20, 5);
    roundtrip(std::string(95, 'x'), "a line wrapping from history into the grid", 20, 3);
    std::string wide;
    for (int i = 0; i < 30; ++i) wide += "ab界界界界界界界界界界cd\r\n";
    roundtrip(wide, "wide glyphs at the wrap (padding kept, then dropped on join)", 11, 4);
    roundtrip("\x1b[1;31mred\x1b[0m \x1b[38;2;1;2;3m\x1b[48;5;200mtrue\x1b[4:3;58;5;9mcurly\x1b[0m plain\r\n\x1b[7mrev",
              "pens of every kind", 40, 4);
    roundtrip("e\xcc\x81 a\xcc\x88\xcc\x81 \xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd", "combining marks and emoji", 20, 3);
    roundtrip("\xf0\x9f\x87\xae\xf0\x9f\x87\xb3 \xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7 \xe2\x9d\xa4\xef\xb8\x8f x",
              "grapheme clusters: flag, ZWJ family, VS16", 20, 3);
    roundtrip("\x1b]8;;https://a.example\x1b\\link\x1b]8;;\x1b\\ mid \x1b]8;id=x;https://b.example\x1b\\other\x1b]8;;\x1b\\",
              "hyperlinks", 40, 3);
    roundtrip(many + "\x1b[?1049h\x1b[Hvim here\x1b[5;3Hstatus", "a full-screen program over history", 30, 6);
    roundtrip(many + "\x1b[2;5r\x1b[?2004h\x1b[?1006h\x1b[?1000h\x1b[3 q\x1b]2;the title\x1b\\\x1b[4;2H", "modes, region, title", 30, 6);
    roundtrip("\x1b[44m\x1b[2Jcoloured erase", "an erase in colour (trailing coloured blanks kept)", 20, 4);
}

void test_random() {
    static constexpr std::string_view pieces[] = {
        "a", "word ", "界", "e\xcc\x81", "\r\n", "\r\n", "\r\n", "\x1b[1m", "\x1b[0m", "\x1b[31m", "\x1b[38;5;123m",
        "\x1b[48;2;9;8;7m", "\x1b[4:3m", "\x1b[7m", "\x1b[H", "\x1b[3;7H", "\x1b[K", "\x1b[A", "\x1b[5C", "\t",
        "\x1b]8;;u1\x1b\\", "\x1b]8;;\x1b\\", "\x1b[?25l", "\x1b[?2004h", "👍", "\x1b[L", "\x1b[2M", "\x1b[3@",
        "\x1b[P", "a long run of text that will wrap more than once at a narrow width ", "\x1b[?1049h", "\x1b[?1049l",
    };
    for (unsigned seed = 1; seed <= 300; ++seed) {
        std::mt19937 rng{seed};
        std::string in;
        for (int i = 0; i < 400; ++i) in += pieces[rng() % std::size(pieces)];
        char what[40];
        std::snprintf(what, sizeof what, "random stream, seed %u", seed);
        const int before = failures;
        roundtrip(in, what, 13 + static_cast<int>(seed % 17), 3 + static_cast<int>(seed % 6), 50 + static_cast<int>(seed % 200));
        if (failures != before) return;
    }
}

void test_pieces() {
    term::Model a = model(30, 5);
    std::string in;
    for (int i = 0; i < 50; ++i) in += "\x1b[3" + std::to_string(i % 8) + "mrow " + std::to_string(i) + std::string(static_cast<std::size_t>(i % 40), '-') + "\r\n";
    (void)term::feed_output(a, in);
    std::string p;
    const auto h = static_cast<std::size_t>(a.screen.history_rows());
    term::pack_begin(p, a, h);
    for (std::size_t r = 0; r < h; ++r) term::pack_row(p, a.screen, a.screen.abs_row_cells(static_cast<std::int64_t>(r)), a.screen.wrapped_abs(static_cast<std::int64_t>(r)));
    term::pack_end(p, a);
    check(p == term::pack(a), "a pack assembled row by row is pack()'s, byte for byte");
}

void test_damage() {
    term::Model a = model(30, 5);
    std::string in;
    for (int i = 0; i < 80; ++i) in += "line " + std::to_string(i) + "\r\n";
    (void)term::feed_output(a, in);
    const std::string p = term::pack(a);
    for (std::size_t cut : {std::size_t{0}, std::size_t{3}, std::size_t{12}, p.size() / 2, p.size() - 1}) {
        term::Model b = model(30, 5);
        check(!term::unpack(b, std::string_view(p).substr(0, cut)), "a pack cut short is refused");
        check(b.screen.size().cols == 30 && b.screen.size().rows == 5, "...and leaves the terminal its size");
    }
    term::Model c = model(30, 5);
    check(!term::unpack(c, "\x1b[31mterminal bytes"), "terminal bytes aren't a pack");
    // its grid, from its head alone (what a host checks before it sizes anything to it)
    check(term::pack_size(p) == toe::Extent{30, 5}, "pack_size reads the grid a pack was made at");
    check(term::pack_size("\x1b[31mterminal bytes") == toe::Extent{} && term::pack_size(std::string_view(p).substr(0, term::kPackMagic.size())) == toe::Extent{},
          "...and none from what is no pack, or one cut before its size");
    {   // a history count no pack of this size could hold (2^40 rows): refused, nothing reserved for it
        std::string lie{term::kPackMagic};
        lie += static_cast<char>(30);
        lie += static_cast<char>(5);
        for (int i = 0; i < 5; ++i) lie += static_cast<char>(0x80);   // LEB128 of 1 << 40
        lie += static_cast<char>(0x20);
        lie += p.substr(term::kPackMagic.size() + 3);
        term::Model e = model(30, 5);
        bool threw = false, took = true;
        try {
            took = term::unpack(e, lie);
        } catch (...) {
            threw = true;
        }
        check(!threw && !took && e.screen.size().cols == 30, "a history count past what the pack holds is refused (no reservation, no throw)");
    }
    std::string bad = p;
    bad[term::kPackMagic.size()] = static_cast<char>(0x7f);
    term::Model d = model(30, 5);
    (void)term::unpack(d, bad);  // (a damaged header: anything but a crash)
}

// Where the shell is (OSC 7, or ConEmu's OSC 9;9) survives both: a host titles
// tabs and opens new ones by it, and the shell says it again only at its next prompt.
void test_where() {
    for (const char *in : {"\x1b]7;file://box/home/u/proj\x1b\\$ ", "\x1b]9;9;\"C:\\Users\\u\"\x07> "}) {
        term::Model a = model(30, 5);
        (void)term::feed_output(a, in);
        term::Model b = model(30, 5);
        check(term::unpack(b, term::pack(a)) && b.working_dir == a.working_dir, "a pack keeps the working dir");
        term::Model c = model(30, 5);
        (void)term::feed_output(c, term::vt_snapshot(a));
        check(c.working_dir == a.working_dir, "a vt snapshot keeps the working dir");
    }
}

void bench() {
    using clk = std::chrono::steady_clock;
    term::Model a = model(120, 40, 10000);
    std::string in;
    for (int i = 0; i < 10000; ++i)
        in += "\x1b[32m" + std::to_string(i) + "\x1b[0m: compiling module_" + std::to_string(i) + ".cpp ... \x1b[1mok\x1b[0m\r\n";
    (void)term::feed_output(a, in);
    const auto ms = [](clk::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    double paint_ms = 1e9, feed_ms = 1e9, pack_ms = 1e9, unpack_ms = 1e9;
    std::string paint, p;
    for (int run = 0; run < 5; ++run) {  // (the best of five: warm, as a host that does it often is)
        paint.clear();
        auto t0 = clk::now();
        term::paint_lines(paint, a.screen, 0, a.screen.viewport_to_abs(0) + a.screen.size().rows);
        paint_ms = std::min(paint_ms, ms(clk::now() - t0));
        term::Model b = model(120, 40, 10000);
        t0 = clk::now();
        (void)term::feed_output(b, paint);
        feed_ms = std::min(feed_ms, ms(clk::now() - t0));
        t0 = clk::now();
        p = term::pack(a);
        pack_ms = std::min(pack_ms, ms(clk::now() - t0));
        term::Model c = model(120, 40, 10000);
        t0 = clk::now();
        check(term::unpack(c, p), "bench: unpack");
        unpack_ms = std::min(unpack_ms, ms(clk::now() - t0));
        if (run == 0) same(a, c, "bench: the 10k-line terminal");
    }
    std::printf("10k lines: paint %.2f ms + parse %.2f ms (%zu KB)  vs  pack %.2f ms + unpack %.2f ms (%zu KB)\n", paint_ms, feed_ms,
                paint.size() / 1024, pack_ms, unpack_ms, p.size() / 1024);
}

}  // namespace

int main(int argc, char **argv) {
    if (argc > 1 && std::string_view(argv[1]) == "bench") {  // (for a profiler: the bench alone, a few times)
        for (int k = 0; k < 10; ++k) bench();
        return failures ? 1 : 0;
    }
    test_cases();
    test_random();
    test_pieces();
    test_damage();
    test_where();
    std::printf("%d round trips, %d also checked through reflows\n", roundtrips, reflowed);
    bench();
    std::printf(failures ? "pack: %d failure(s)\n" : "pack: ok\n", failures);
    return failures ? 1 : 0;
}
