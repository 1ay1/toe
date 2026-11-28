// toe/tests/agent_bench.cpp -- what an agent's terminal session costs toe at
// three history caps: a width change (a tiling WM opening a window), the
// agent's answer to it (maya's HardReset: ED2 + ED3 and the whole transcript
// reprinted), and a clear alone. None of it may grow with the cap beyond
// what the bytes themselves cost.
#include "toe/term/update.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

using Clock = std::chrono::steady_clock;

static std::string agent_chunk(int i) {
    std::string s;
    if (i % 40 == 0) s += "\x1b]133;A\a\x1b[1;35m\xe2\x9d\xaf\x1b[0m \x1b]133;B\afix it\r\n\x1b]133;C\a";
    switch (i % 5) {
        case 0: s += "\x1b[1m\xe2\x97\x8f\x1b[0m Reading \x1b[36msrc/app/session.cpp\x1b[0m \x1b[2m(lines " + std::to_string(i) + ")\x1b[0m\r\n"; break;
        case 1: s += "  \xe2\x94\x82 \x1b[38;5;" + std::to_string(16 + i % 200) + "m" + std::string(60 + i % 90, static_cast<char>('a' + i % 26)) + "\x1b[0m\r\n"; break;
        case 2: s += "The view is rebuilt every frame, and \x1b[3meach\x1b[0m rebuild walks rows that never changed; "
                     "that is the part to cut, so the frame only pays for what is on screen \xe2\x80\x94 " + std::to_string(i) + "\r\n"; break;
        case 3: s += "\x1b[32m+\x1b[0m    if (dirty) redraw(" + std::to_string(i) + ");   // \xe4\xb8\xad\xe6\x96\x87 \xf0\x9f\x9a\x80\r\n"; break;
        default: s += "\x1b[48;5;236m " + std::string(200, '-') + " \x1b[0m\r\n"; break;
    }
    if (i % 40 == 39) s += "\x1b]133;D;0\a";
    return s;
}

static double ms_since(Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); }

int main() {
    std::string transcript;   // 20k lines: a long agent thread, reprinted
    for (int i = 0; i < 20000; ++i) transcript += agent_chunk(i);
    for (int cap : {1000, 10000, 100000}) {
        if (const char* only = std::getenv("AB_CAP"); only && std::atoi(only) != cap) continue;
        toe::term::Config cfg;
        cfg.scrollback_lines = cap;
        toe::term::Model m{cfg, toe::Extent{116, 34}};
        std::string fill;
        for (int i = 0; i < cap + 2000; ++i) fill += agent_chunk(i);
        auto a = Clock::now();
        (void)toe::term::feed_output(m, fill);
        const double fill_ms = ms_since(a);
        // a drag: every column for 40 columns and back
        double first = 0, sum = 0, worst = 0;
        for (int i = 0; i < 80; ++i) {
            const int w = i < 40 ? 115 - i : 76 + (i - 40);
            a = Clock::now();
            toe::term::resize(m, toe::Extent{w, 34});
            const double t = ms_since(a);
            if (i == 0) first = t;
            sum += t; worst = std::max(worst, t);
        }
        toe::term::resize(m, toe::Extent{116, 34});
        // the agent's answer to the resize
        a = Clock::now();
        (void)toe::term::feed_output(m, "\x1b[?2026h\x1b[H\x1b[2J\x1b[3J" + transcript + "\x1b[?2026l");
        const double reprint = ms_since(a);
        (void)toe::term::feed_output(m, fill);   // history full again
        a = Clock::now();
        (void)toe::term::feed_output(m, "\x1b[H\x1b[2J\x1b[3J");
        const double clear = ms_since(a);
        std::printf("cap %6d: fill %6.1f ms | resize first %6.2f mean %6.2f worst %6.2f ms | ED3+reprint 20k %6.1f ms | ED3 alone %5.2f ms\n",
                    cap, fill_ms, first, sum / 80, worst, reprint, clear);
    }
    return 0;
}
