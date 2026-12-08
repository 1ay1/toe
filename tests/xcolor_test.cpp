// SPDX-License-Identifier: LGPL-2.0-or-later
//
// xcolor_test — X11 colour specs parse exactly as Xlib's XParseColor does.
//
// The expected values are what real xterm reports (8-bit TrueColor visual)
// for each form; they were cross-checked against libX11's XParseColor over
// 2200 random specs. Includes the esctest2 colour-test vectors and the OSC
// paths that use them.

#include "toe/term/update.hpp"
#include "toe/term/xcolor.hpp"

#include <cstdio>
#include <string>
#include <variant>

using namespace toe;

static int failures = 0;
static void expect(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what);
    }
}

static std::string report(std::string_view spec) {
    auto c = term::parse_x_color(spec);
    if (!c) return "none";
    char b[32];
    std::snprintf(b, sizeof b, "%04x/%04x/%04x", c->r, c->g, c->b);
    return b;
}

int main() {
    struct V { const char *spec, *want; };
    static const V vectors[] = {
        {"rgb:f0f0/f0f0/f0f0", "f0f0/f0f0/f0f0"}, {"rgb:8/8/8", "8888/8888/8888"},
        {"rgb:1/2/3/4", "1111/2222/3333"}, {"rgb:1/2", "none"}, {"rgb:12345/0/0", "none"},
        {"#fff", "f0f0/f0f0/f0f0"}, {"#aabbcc", "aaaa/bbbb/cccc"}, {"#f00f00f00", "f0f0/f0f0/f0f0"},
        {"#800080008000", "8080/8080/8080"}, {"#12", "none"}, {"#ggg", "none"},
        {"rgbi:1/1/1", "ffff/ffff/ffff"}, {"rgbi:0.5/0.5/0.5", "c1c1/bbbb/bbbb"}, {"rgbi:2/0/0", "6b6b/0000/0000"} /* out of range: Xlib accepts it (oracle-checked) */,
        {"CIEXYZ:0.5/0.5/0.5", "dddd/b5b5/a0a0"}, {"CIEuvY:0.5/0.5/0.5", "ffff/a3a3/aeae"},
        {"CIExyY:0.5/0.5/0.5", "f7f7/b3b3/0e0e"}, {"CIELab:1/1/1", "6c6c/6767/6767"},
        {"CIELab:0.5/0.5/0.5", "5252/4f4f/4f4f"}, {"CIELuv:1/1/1", "1616/1414/0e0e"},
        {"TekHVC:1/1/1", "1a1a/1313/0f0f"}, {"TekHVC:0.5/0.5/0.5", "1111/1313/0e0e"},
        {"red", "ffff/0000/0000"}, {"SlateGray", "7070/8080/9090"}, {"dark slate gray", "2f2f/4f4f/4f4f"},
        {"GRAY70", "b3b3/b3b3/b3b3"}, {"darkslate gray", "none"}, {" red", "none"}, {"", "none"},
    };
    for (const auto &v : vectors) {
        const std::string got = report(v.spec);
        if (got != v.want) {
            ++failures;
            std::printf("FAIL %-22s got %s want %s\n", v.spec, got.c_str(), v.want);
        }
    }

    // Through the OSC layer: set by name, query, reply terminator follows the request.
    term::Model m{term::Config{}, Extent{10, 2}};
    auto replies = [&](std::string_view in) {
        std::string out;
        for (auto &c : term::feed_output(m, in))
            if (auto *w = std::get_if<WriteChild>(&c)) out += w->bytes;
        return out;
    };
    expect(replies("\x1b]4;1;CIELab:1/1/1\a\x1b]4;1;?\a") == "\x1b]4;1;rgb:6c6c/6767/6767\a",
           "OSC 4 accepts Xcms specs and answers with BEL when asked with BEL");
    expect(replies("\x1b]5;0;SlateGray\x1b\\\x1b]5;0;?\x1b\\") == "\x1b]5;0;rgb:7070/8080/9090\x1b\\",
           "OSC 5 special colours set and report (ST)");
    expect(replies("\x1b]10;#123;#456\a\x1b]10;?;?\a") ==
               "\x1b]10;rgb:1010/2020/3030\a\x1b]11;rgb:4040/5050/6060\a",
           "OSC 10 chains extra specs to 11");
    expect(replies("\x1b]17;red\a\x1b]17;?\a\x1b]117\a\x1b]17;?\a").find("rgb:ffff/0000/0000") != std::string::npos,
           "OSC 17 (highlight bg) sets and reports");
    expect(replies("\x1b]52;c;aGk=\a\x1b]52;c;?\a") == "\x1b]52;c;aGk=\a", "OSC 52 query returns what was set");

    // OSC 22 (kitty's pointer shapes): set, push/pop, fallbacks, query, reset,
    // one stack per screen, RIS empties them
    {
        term::Config pc{};
        pc.pointer_known = [](std::string_view n) { return n != "bogus"; };
        term::Model p{pc, Extent{10, 2}};
        auto said = [&](std::string_view in) {
            std::string out;
            for (auto &c : term::feed_output(p, in))
                if (auto *w = std::get_if<WriteChild>(&c)) out += w->bytes;
            return out;
        };
        (void)said("\x1b]22;grabbing\x1b\\");
        expect(p.screen.pointer_shape() == "grabbing", "OSC 22 sets the pointer");
        (void)said("\x1b]22;>bogus,wait\x1b\\");
        expect(p.screen.pointer_shape() == "wait", "OSC 22 > pushes the first shape the host knows");
        (void)said("\x1b]22;<\x1b\\");
        expect(p.screen.pointer_shape() == "grabbing", "OSC 22 < pops back");
        expect(said("\x1b]22;?pointer,bogus,__current__\a") == "\x1b]22;1,0,grabbing\a", "OSC 22 ? answers support and the current shape");
        (void)said("\x1b[?1049h");
        expect(p.screen.pointer_shape().empty(), "the alternate screen has its own (empty) stack");
        (void)said("\x1b]22;text\x1b\\\x1b[?1049l");
        expect(p.screen.pointer_shape() == "grabbing", "...and the main screen's comes back with it");
        (void)said("\x1b]22;\x1b\\");
        expect(p.screen.pointer_shape().empty(), "OSC 22 with no name resets to the terminal's own");
        (void)said("\x1b]22;pointer\x1b\\\x1b" "c");
        expect(p.screen.pointer_shape().empty(), "RIS empties the stacks");
    }

    std::printf(failures ? "xcolor: %d FAILURES\n" : "ok   xcolor: XParseColor-exact specs and the OSC colour paths\n",
                failures);
    return failures ? 1 : 0;
}
