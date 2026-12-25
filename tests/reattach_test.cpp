// SPDX-License-Identifier: MIT
//
// reattach_test -- what a terminal multiplexer loses when you come back.
//
// tmux, screen and friends re-emulate: they keep their own screen and, on
// attach, redraw it into your terminal. Whatever their emulator doesn't
// keep is gone -- images, the shell's command marks, colours a program set,
// the keyboard protocol it asked for, tab stops. A host (hand's keeper) that
// hands a tab to a new window does it one of three ways, and each must give
// the window the terminal as it was:
//
//   replay   the ring still holds every byte: the window parses them again
//   pack     it doesn't: the keeper's model, packed (toe/term/pack.hpp)
//   vt       a peer without packs (a keeper relaying a far tab): vt_snapshot
//
// Each feature below is a stream and a question about the model it leaves.
// Every way must answer it as the stream itself does. The table printed at
// the end is the report: what each way keeps.

#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "toe/term/pack.hpp"
#include "toe/term/snapshot.hpp"
#include "toe/term/update.hpp"
#include "toe/thp/inband.hpp"

using namespace toe;

namespace {

std::string thp_b64(const std::string &s) { return thp::inband::encode_base64(s); }

int failures = 0;

term::Model model(int cols = 40, int rows = 8, int history = 500) {
    term::Config cfg;
    cfg.scrollback_lines = history;
    return term::Model{cfg, Extent{cols, rows}};
}

struct Feature {
    const char *name;
    std::string stream;
    std::function<std::string(const term::Model &)> says;   // what the model holds of it, as text
    bool vt_too = true;   // must a vt snapshot keep it (else: packs only, reported)
};

std::string num(long long v) { return std::to_string(v); }

std::vector<Feature> features() {
    std::vector<Feature> f;
    f.push_back({"truecolor + styled underline",
                 "\x1b[38;2;10;20;30;4:3;58;2;200;100;0mcurly\x1b[0m\r\n",
                 [](const term::Model &m) {
                     const auto &c = m.screen.abs_row_cells(m.screen.history_rows())[0];
                     const term::Pen want = [] {
                         term::Model x = model();
                         (void)term::feed_output(x, "\x1b[38;2;10;20;30;4:3;58;2;200;100;0mc");
                         return x.screen.abs_row_cells(0)[0].pen;
                     }();
                     return std::string{c.pen == want ? "same pen" : "other pen"} + " " + static_cast<char>(c.cp);
                 }});
    f.push_back({"hyperlink (OSC 8)", "\x1b]8;;https://example.com/x\x1b\\link\x1b]8;;\x1b\\\r\n",
                 [](const term::Model &m) {
                     const auto &c = m.screen.abs_row_cells(m.screen.history_rows())[0];
                     return std::string{m.screen.link_uri(c.link)};
                 }});
    f.push_back({"title and folder (OSC 2, OSC 7)", "\x1b]2;make -j16\x1b\\\x1b]7;file://box/src/app\x1b\\",
                 [](const term::Model &m) { return m.screen.window_title() + "|" + m.working_dir; }});
    f.push_back({"shell marks (OSC 133): commands, exit codes",
                 "\x1b]133;A\x07$ \x1b]133;B\x07make\r\n\x1b]133;C\x07built\r\n\x1b]133;D;2\x07"
                 "\x1b]133;A\x07$ \x1b]133;B\x07ls\r\n\x1b]133;C\x07a b\r\n\x1b]133;D;0\x07\x1b]133;A\x07$ \x1b]133;B\x07",
                 [](const term::Model &m) {
                     std::string s = num(static_cast<long long>(m.commands.size())) + " zone " + num(static_cast<int>(m.commands.zone()));
                     for (const auto &b : m.commands.blocks())
                         s += " [" + num(b.prompt_row) + " " + num(b.output_row) + " " + (b.exit_code ? num(*b.exit_code) : std::string{"-"}) + " " + b.line + "]";
                     return s;
                 }});
    f.push_back({"colours a program set (OSC 4/10/11/12)",
                 "\x1b]4;1;rgb:12/34/56\x07\x1b]10;rgb:aa/bb/cc\x07\x1b]11;rgb:01/02/03\x07\x1b]12;rgb:ff/00/ff\x07",
                 [](const term::Model &m) {
                     const auto &p = m.screen.palette();
                     const auto hex = [](Rgb c) { return num(c.r) + "." + num(c.g) + "." + num(c.b); };
                     return hex(p.by_index(1)) + " " + hex(p.default_fg()) + " " + hex(p.default_bg()) + " " +
                            (p.cursor() ? hex(*p.cursor()) : std::string{"-"});
                 }});
    f.push_back({"kitty keyboard flags, pushed", "\x1b[>1u\x1b[>3u",
                 [](const term::Model &m) {
                     std::string s = num(m.screen.kitty_keyboard_flags()) + ":";
                     for (auto v : m.screen.kitty_keyboard_stack(false)) s += num(v) + ",";
                     return s;
                 }});
    f.push_back({"tab stops a program set", "\x1b[3g\x1b[6G\x1bH\x1b[15G\x1bH\r",
                 [](const term::Model &m) {
                     term::Model x = m;   // where a tab goes now: from column 0, twice
                     (void)term::feed_output(x, "\x1b[?25h\r\t");
                     const int one = x.screen.cursor_state().pos.col.v;
                     (void)term::feed_output(x, "\t");
                     return num(one) + "," + num(x.screen.cursor_state().pos.col.v);
                 }});
    f.push_back({"line drawing charset (DEC graphics)", "\x1b(0", [](const term::Model &m) {
                     return std::string{m.screen.cursor_state().g0_graphics ? "graphics" : "ascii"};
                 }});
    f.push_back({"modes: mouse, paste, focus, cursor", "\x1b[?1002h\x1b[?1006h\x1b[?2004h\x1b[?1004h\x1b[5 q\x1b[?25l",
                 [](const term::Model &m) {
                     const auto mc = m.screen.mouse_context();
                     return num(static_cast<int>(mc.tracking)) + num(static_cast<int>(mc.encoding)) + (m.screen.bracketed_paste() ? "P" : "") +
                            (m.screen.focus_reporting() ? "F" : "") + (m.screen.cursor_shown() ? "C" : "c");
                 }});
    f.push_back({"alternate screen (an editor open)", "under\r\n\x1b[?1049h\x1b[2;3Hvim here",
                 [](const term::Model &m) {
                     const auto c = m.screen.cursor_state().pos;
                     std::string s = m.screen.on_alt_screen() ? "alt " : "main ";
                     for (const auto &cell : m.screen.abs_row_cells(m.screen.history_rows() + 1))
                         if (cell.cp > ' ') s += static_cast<char>(cell.cp);
                     return s + " @" + num(c.row.v) + "," + num(c.col.v);
                 }});
    f.push_back({"an image (kitty graphics)", "\x1b_Ga=T,f=24,s=2,v=1,c=2,r=1;AAAAAAAA\x1b\\\r\n",
                 [](const term::Model &m) { return num(static_cast<long long>(m.screen.picture_draws().size())); }});
    const auto pictures = [](const term::Model &m) {
        std::string s;
        const auto &g = m.screen.graphics();
        for (const auto &p : g.placements()) {
            const auto *img = g.image_by_key(p.image);
            std::uint64_t h = 1469598103934665603ull;
            if (img != nullptr)
                for (const auto b : img->rgba) h = (h ^ b) * 1099511628211ull;
            s += "[" + num(p.row) + "," + num(p.col) + " id" + num(p.image_id) + " " + (img ? num(img->width) + "x" + num(img->height) : "?") +
                 " #" + num(static_cast<long long>(h & 0xffffff)) + "]";
        }
        return s;
    };
    f.push_back({"an image scrolled into the history",
                 "\x1b_Ga=T,f=24,i=7,s=2,v=1,c=2,r=1;/wAAAP8A\x1b\\\r\n" + std::string(20, '\n'), pictures});
    f.push_back({"a sixel picture (no id)", "\x1bPq#0;2;100;0;0#1;2;0;0;100#0~~#1~~\x1b\\\r\n", pictures});
    f.push_back({"progress (OSC 9;4)", "\x1b]9;4;1;40\x07",
                 [](const term::Model &m) { return num(static_cast<int>(m.progress.state)) + ":" + num(m.progress.percent); }});
    return f;
}

}  // namespace

int main() {
    std::printf("%-46s %-8s %-8s %s\n", "kept on reattach", "replay", "pack", "vt");
    for (const Feature &f : features()) {
        term::Model a = model();
        (void)term::feed_output(a, f.stream);
        const std::string want = f.says(a);
        if (want == f.says(model())) {   // the stream must do something, or "kept" proves nothing
            std::printf("FAIL %s: the stream left nothing to keep (\"%s\")\n", f.name, want.c_str());
            ++failures;
            continue;
        }

        term::Model replay = model();
        (void)term::feed_output(replay, f.stream);
        term::Model packed = model();
        const bool unpacked = term::unpack(packed, term::pack(a));
        term::Model vt = model();
        (void)term::feed_output(vt, term::vt_snapshot(a));

        const bool r_ok = f.says(replay) == want, p_ok = unpacked && f.says(packed) == want, v_ok = f.says(vt) == want;
        std::printf("%-46s %-8s %-8s %s\n", f.name, r_ok ? "kept" : "LOST", p_ok ? "kept" : "LOST", v_ok ? "kept" : f.vt_too ? "LOST" : "lost (ok)");
        if (!p_ok) std::printf("    pack: want \"%s\" got \"%s\"\n", want.c_str(), f.says(packed).c_str());
        if (!v_ok) std::printf("    vt:   want \"%s\" got \"%s\"\n", want.c_str(), f.says(vt).c_str());
        if (!r_ok || !p_ok || (!v_ok && f.vt_too)) ++failures;
    }
    if (failures != 0) std::printf("reattach: %d feature(s) lost\n", failures);
    else std::printf("reattach: every feature kept, every way\n");
    {   // and fast: a busy tab -- 10k lines of history, a 1024x1024 picture, 50 commands
        term::Model a = model(120, 40, 10000);
        std::string s;
        for (int i = 0; i < 50; ++i) s += "\x1b]133;A\x07$ \x1b]133;B\x07make\r\n\x1b]133;C\x07" + std::string("building target ") + std::to_string(i) + "\r\n\x1b]133;D;0\x07";
        for (int i = 0; i < 10000; ++i) s += "\x1b[3" + std::to_string(i % 8) + "mline " + std::to_string(i) + " of the build log, with some width to it\x1b[0m\r\n";
        (void)term::feed_output(a, s);
        std::string px(1024 * 1024 * 4, '\x7f');
        (void)term::feed_output(a, "\x1b_Ga=T,f=32,s=1024,v=1024,i=9,c=20,r=10,q=2;" + thp_b64(px) + "\x1b\\");
        const auto t0 = std::chrono::steady_clock::now();
        const std::string p = term::pack(a);
        const auto t1 = std::chrono::steady_clock::now();
        term::Model b = model(120, 40, 10000);
        const bool ok = term::unpack(b, p);
        const auto t2 = std::chrono::steady_clock::now();
        const std::string v = term::vt_snapshot(a);
        const auto t3 = std::chrono::steady_clock::now();
        term::Model c = model(120, 40, 10000);
        (void)term::feed_output(c, v);
        const auto t4 = std::chrono::steady_clock::now();
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
        std::printf("busy tab: pack %.1f ms + unpack %.1f ms (%zu KB); vt %.1f ms + parse %.1f ms (%zu KB); %s\n", ms(t1 - t0), ms(t2 - t1),
                    p.size() >> 10, ms(t3 - t2), ms(t4 - t3), v.size() >> 10,
                    ok && b.commands.size() == a.commands.size() && b.screen.graphics().placements().size() == 1 ? "all there" : "MISSING");
        if (!ok || b.screen.graphics().placements().size() != 1) ++failures;
    }
    return failures == 0 ? 0 : 1;
}
