// toe/tests/full_history_bench.cpp -- parse+screen throughput with the history
// FULL (every new line evicts the oldest), at three history caps, on an
// agent's output: colour, wide glyphs, long wrapped lines, prompt marks.
// The cost per byte must not grow with the cap.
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

int main() {
    std::string payload;
    for (int i = 0; payload.size() < (8u << 20); ++i) payload += agent_chunk(i);
    for (int cap : {1000, 10000, 100000}) {
        if (const char* only = std::getenv("FHB_CAP"); only && std::atoi(only) != cap) continue;
        toe::term::Config cfg;
        cfg.scrollback_lines = cap;
        toe::term::Model m{cfg, toe::Extent{116, 34}};
        std::string fill;
        for (int i = 0; i < cap + 2000; ++i) fill += agent_chunk(i);
        (void)toe::term::feed_output(m, fill);   // history full
        double best = 1e30;
        for (int r = 0; r < 3; ++r) {
            const auto a = Clock::now();
            for (std::size_t off = 0; off < payload.size(); off += 64 * 1024)   // a pty's reads
                (void)toe::term::feed_output(m, std::string_view{payload}.substr(off, 64 * 1024));
            best = std::min(best, std::chrono::duration<double>(Clock::now() - a).count());
        }
        std::printf("history cap %6d: %7.1f MiB/s  (history rows %d)\n", cap,
                    static_cast<double>(payload.size()) / (1024.0 * 1024.0) / best, m.screen.history_rows());
    }
    return 0;
}
