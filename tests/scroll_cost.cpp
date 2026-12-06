// scroll_cost: ns per scrolled line, before and after the scrollback is full.
#include <chrono>
#include <cstdio>
#include <string>
#include "toe/term/update.hpp"
int main() {
    std::string line(80, 'x');
    line += "\r\n";
    std::string chunk;
    for (int i = 0; i < 1000; ++i) chunk += line;
    for (int sb : {10000, 2000}) {
        toe::term::Config cfg;
        cfg.scrollback_lines = sb;
        toe::term::Model m{cfg, toe::Extent{120, 40}};
        for (int phase = 0; phase < 4; ++phase) {
            const auto t0 = std::chrono::steady_clock::now();
            for (int k = 0; k < 20; ++k) (void)toe::term::feed_output(m, chunk);
            const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 20000;
            std::printf("scrollback %5d, lines %6d..: %6.1f ns/line\n", sb, phase * 20000, ns);
        }
    }
}
