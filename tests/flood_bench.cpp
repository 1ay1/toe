// flood_bench: zero's two hot loops on a real build log, alone.
//   server: a tab's model (scrollback 10000), fed in 64 KiB reads
//   client: the mirror of your terminal (no scrollback), fed the same
// Best of 5. Usage: flood_bench <file> [cols rows]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "toe/term/update.hpp"

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::ifstream f(argv[1], std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string data = ss.str();
    const int cols = argc > 3 ? std::atoi(argv[2]) : 120, rows = argc > 3 ? std::atoi(argv[3]) : 40;
    std::vector<int> sbs = {10000, 0};
    if (const char* e = std::getenv("FB_SB")) {  // e.g. FB_SB=10000,1000,100,0
        sbs.clear();
        for (std::string_view s = e; !s.empty();) {
            const auto c = s.find(',');
            sbs.push_back(std::atoi(std::string(s.substr(0, c)).c_str()));
            s = c == s.npos ? std::string_view{} : s.substr(c + 1);
        }
    }
    for (const int sb : sbs) {
        double best = 1e9;
        for (int r = 0; r < 5; ++r) {
            toe::term::Config cfg;
            cfg.scrollback_lines = sb;
            toe::term::Model m{cfg, toe::Extent{cols, rows}};
            if (std::getenv("FB_REGION"))  // as zero's client: a region leaving the last row (its bar) out
                (void)toe::term::feed_output(m, "\x1b[1;" + std::to_string(rows - 1) + "r");
            const auto t0 = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < data.size(); i += 65536)
                (void)toe::term::feed_output(m, std::string_view(data).substr(i, 65536));
            best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        }
        std::printf("%-8s scrollback %5d: %6.1f ms  %6.0f MB/s  %.2f ns/byte\n", sb ? "server" : "client", sb, best * 1000,
                    data.size() / best / 1e6, best * 1e9 / data.size());
    }
}
