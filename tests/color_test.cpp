// SPDX-License-Identifier: MIT
//
// The embedder's colour scheme versus the app's colour edits.
//
// Resets (OSC 104, OSC 110-119, RIS) must go back to the colours the host
// CONFIGURED, not toe's built-in palette: a user on a light theme whose app
// ran `OSC 104` saw slots 0-15 snap to toe's dark Tango set. Slots 16-255
// reset to the xterm cube and grey ramp.

#include "toe/term/update.hpp"

#include <array>
#include <cstdio>
#include <string>
#include <string_view>

using namespace toe;

static int failures = 0;

static void expect(bool cond, const char *what) {
    std::printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond) ++failures;
}

static std::string ask(term::Model &m, std::string_view q) {
    std::string r;
    for (const Cmd &c : term::feed_output(m, q))
        if (const auto *w = std::get_if<WriteChild>(&c)) r += w->bytes;
    return r;
}

// A scheme unlike toe's built-ins in every slot: slot i = (i, 100+i, 200).
static std::array<Rgb, 16> scheme() {
    std::array<Rgb, 16> a{};
    for (int i = 0; i < 16; ++i)
        a[static_cast<std::size_t>(i)] = rgb(static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(100 + i), 200);
    return a;
}

static bool slots_are_scheme(const term::Palette &p) {
    const auto s = scheme();
    for (std::uint8_t i = 0; i < 16; ++i)
        if (p.by_index(i) != s[i]) return false;
    return true;
}

int main() {
    const Rgb fg = rgb(10, 20, 30), bg = rgb(240, 240, 230);
    const Rgb cur = rgb(1, 2, 3), sel_bg = rgb(4, 5, 6), sel_fg = rgb(7, 8, 9);

    // --- the old embedder path: 16 index edits + set_default_palette_colors --
    {
        term::Model m{term::Config{}, Extent{10, 2}};
        auto &s = m.screen;
        const auto sc = scheme();
        for (std::uint8_t i = 0; i < 16; ++i)
            s.edit_color({term::Screen::ColorEdit::Target::index, i, false, sc[i]});
        s.set_default_palette_colors(fg, bg);
        expect(s.color_edits().empty(), "legacy: the configured scheme is not an app edit");
        expect(!s.palette().index_overridden(1) && !s.palette().overridden(10), "legacy: nothing overridden");

        (void)term::feed_output(m, "\033]4;1;#ff0000\033\\");
        expect(s.palette().index_overridden(1), "legacy: OSC 4 marks slot 1 overridden");
        (void)term::feed_output(m, "\033]104;1\033\\");
        expect(s.palette().by_index(1) == sc[1], "legacy: OSC 104;1 restores the configured slot 1");

        (void)term::feed_output(m, "\033]4;1;#ff0000;5;#00ff00;200;#123456\033\\\033]104\033\\");
        expect(slots_are_scheme(s.palette()), "legacy: OSC 104 restores all 16 configured slots");
        expect(s.palette().by_index(200) == term::Palette::builtin(200), "legacy: OSC 104 restores slot 200 to the cube");

        (void)term::feed_output(m, "\033]10;#ff0000\033\\\033]11;#00ff00\033\\");
        expect(s.palette().overridden(10) && s.palette().overridden(11), "legacy: OSC 10/11 mark fg/bg overridden");
        (void)term::feed_output(m, "\033]110\033\\\033]111\033\\");
        expect(s.palette().default_fg() == fg && s.palette().default_bg() == bg,
               "legacy: OSC 110/111 restore the configured fg/bg");
        expect(!s.palette().overridden(10) && !s.palette().overridden(11), "legacy: fg/bg no longer overridden");

        (void)term::feed_output(m, "\033]4;3;#ff0000\033\\\033]10;#ff0000\033\\\033c");
        expect(slots_are_scheme(s.palette()) && s.palette().default_fg() == fg,
               "legacy: RIS restores the configured scheme, not toe's built-ins");
        expect(ask(m, "\033]4;2;?\033\\") == "\033]4;2;rgb:0202/6666/c8c8\033\\",
               "legacy: OSC 4 query after RIS reports the configured slot");
    }

    // --- set_base_palette: the whole scheme, cursor and selection ----------
    {
        term::Model m{term::Config{}, Extent{10, 2}};
        auto &s = m.screen;
        s.set_base_palette(scheme(), fg, bg, cur, sel_bg, sel_fg);
        const auto &p = s.palette();
        expect(slots_are_scheme(p) && p.default_fg() == fg && p.default_bg() == bg, "set_base_palette is current");
        expect(p.cursor() == cur && p.selection_bg() == sel_bg && p.selection_fg() == sel_fg,
               "set_base_palette sets cursor and selection colours");
        expect(ask(m, "\033]12;?\033\\") == "\033]12;rgb:0101/0202/0303\033\\",
               "OSC 12 query reports the configured cursor colour");
        expect(ask(m, "\033]17;?\033\\") == "\033]17;rgb:0404/0505/0606\033\\",
               "OSC 17 query reports the configured selection bg");
        expect(ask(m, "\033]19;?\033\\") == "\033]19;rgb:0707/0808/0909\033\\",
               "OSC 19 query reports the configured selection fg");

        (void)term::feed_output(m, "\033]12;#ff0000\033\\\033]17;#00ff00\033\\\033]19;#0000ff\033\\");
        expect(p.overridden(12) && p.overridden(17) && p.overridden(19), "OSC 12/17/19 mark overrides");
        expect(p.cursor() == rgb(255, 0, 0) && p.selection_bg() == rgb(0, 255, 0), "effective cursor/selection follow the app");
        (void)term::feed_output(m, "\033]112\033\\\033]117\033\\\033]119\033\\");
        expect(p.cursor() == cur && p.selection_bg() == sel_bg && p.selection_fg() == sel_fg,
               "OSC 112/117/119 restore the configured cursor and selection");
        expect(!p.overridden(12) && !p.overridden(17) && !p.overridden(19), "no override after the resets");

        (void)term::feed_output(m, "\033]12;#ff0000\033\\\033]4;0;#ffffff\033\\\033]11;#000000\033\\\033c");
        expect(slots_are_scheme(p) && p.default_bg() == bg && p.cursor() == cur, "RIS restores the configured base");

        // Without a configured cursor, an unset cursor still follows fg.
        s.set_base_palette(scheme(), fg, bg);
        expect(!p.cursor() && p.cursor_color() == fg, "no configured cursor: cursor follows fg");
        expect(ask(m, "\033]12;?\033\\") == "\033]12;rgb:0a0a/1414/1e1e\033\\", "OSC 12 query then reports fg");
        expect(!p.selection_bg() && p.dynamic(17) == bg, "no configured selection bg: query reports bg");

        // set_base_palette drops app overrides.
        (void)term::feed_output(m, "\033]4;7;#ff00ff\033\\");
        s.set_base_palette(scheme(), fg, bg);
        expect(!p.index_overridden(7) && s.color_edits().empty(), "set_base_palette drops app overrides");
    }

    // --- the colour edit log is bounded ------------------------------------
    {
        term::Model m{term::Config{}, Extent{10, 2}};
        auto &s = m.screen;
        std::string burst;
        for (int i = 0; i < 2000; ++i) burst += "\033]4;1;#ff0000\033\\\033]10;#00ff00\033\\\033]104;1\033\\";
        (void)term::feed_output(m, burst);
        expect(s.color_edits().size() <= 2, "2000 repeated OSC edits keep one log entry per target");
        for (int i = 0; i < 256; ++i) (void)term::feed_output(m, "\033]4;" + std::to_string(i) + ";#010203\033\\");
        (void)term::feed_output(m, "\033]104\033\\");
        expect(s.color_edits().size() <= 3, "OSC 104 drops the index edits it covers");

        // Replaying the log over a fresh palette reproduces palette().
        (void)term::feed_output(m, "\033]4;9;#abcdef\033\\\033]11;#222222\033\\\033]12;#333333\033\\");
        term::Screen r{Extent{10, 2}};
        for (const auto &e : s.color_edits()) r.edit_color(e);
        bool same = r.palette().default_fg() == s.palette().default_fg() &&
                    r.palette().default_bg() == s.palette().default_bg() &&
                    r.palette().cursor() == s.palette().cursor();
        for (int i = 0; i < 256; ++i)
            same = same && r.palette().by_index(static_cast<std::uint8_t>(i)) ==
                               s.palette().by_index(static_cast<std::uint8_t>(i));
        expect(same, "replaying the bounded log reproduces the live palette");
        (void)term::feed_output(m, "\033c");
        expect(s.color_edits().size() <= 1, "RIS empties the log");
    }

    // --- DECSCNM is tracked ----------------------------------------------------
    {
        term::Model m{term::Config{}, Extent{10, 2}};
        (void)term::feed_output(m, "\033[?5h");
        expect(m.screen.reverse_video(), "DECSCNM set: reverse_video()");
        expect(ask(m, "\033[?5$p") == "\033[?5;1$y", "DECRQM ?5 reports set");
        (void)term::feed_output(m, "\033[?5l");
        expect(!m.screen.reverse_video(), "DECSCNM reset");
        (void)term::feed_output(m, "\033[?5h\033c");
        expect(!m.screen.reverse_video(), "RIS clears DECSCNM");
    }

    // --- light or dark: CSI ? 996 n, and mode 2031's notices ---------------------
    {
        term::Model m{term::Config{}, Extent{10, 2}};
        auto &s = m.screen;
        const Rgb ink = rgb(30, 30, 40), paper = rgb(250, 250, 245);
        expect(ask(m, "\033[?996n") == "\033[?997;1n", "996: the default scheme is dark");
        s.set_base_palette(scheme(), ink, paper);
        expect(ask(m, "\033[?996n") == "\033[?997;2n", "996: a light scheme answers 2");
        expect(s.take_color_scheme_report().empty(), "2031 off: no notice owed");
        (void)term::feed_output(m, "\033[?2031h");
        expect(ask(m, "\033[?2031$p") == "\033[?2031;1$y", "DECRQM ?2031 reports set");
        s.set_base_palette(scheme(), paper, ink);
        expect(s.take_color_scheme_report() == "\033[?997;1n", "2031: light -> dark notifies dark");
        expect(s.take_color_scheme_report().empty(), "2031: a notice is sent once");
        s.set_base_palette(scheme(), rgb(200, 200, 200), rgb(10, 10, 10));
        expect(s.take_color_scheme_report() == "\033[?997;1n", "2031: another dark scheme is news too (contour spec)");
        s.set_base_palette(scheme(), rgb(200, 200, 200), rgb(10, 10, 10));
        expect(s.take_color_scheme_report().empty(), "2031: the same scheme again is no news");
        s.set_default_palette_colors(ink, paper);
        expect(s.take_color_scheme_report() == "\033[?997;2n", "2031: the legacy path notifies light");
        (void)term::feed_output(m, "\033]11;#000000\033\\");
        expect(ask(m, "\033[?996n") == "\033[?997;2n", "996: the app's own OSC 11 is not the user's scheme");
    }

    std::printf(failures ? "color: %d FAILURES\n" : "color: PASS\n", failures);
    return failures ? 1 : 0;
}
