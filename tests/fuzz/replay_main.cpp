// SPDX-License-Identifier: LGPL-2.0-or-later
//
// A main() for the fuzz targets without libFuzzer (any compiler, every ctest
// run): replays the files and directories named on the command line (a saved
// corpus, a crash to reproduce), then a fixed-seed set of inputs built from
// the VT dictionary's tokens -- so CI exercises every target's invariants
// even where clang's fuzzer runtime isn't available.

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size);

namespace {

// The input being run, saved to fuzz-crash.bin if it aborts (so a replay
// failure can be minimised and reproduced: run the binary on that file).
const std::string *g_current = nullptr;
void on_abort(int) {
    if (g_current) {
        if (std::FILE *f = std::fopen("fuzz-crash.bin", "wb")) {
            std::fwrite(g_current->data(), 1, g_current->size(), f);
            std::fclose(f);
            std::fprintf(stderr, "the input is in fuzz-crash.bin (%zu bytes)\n", g_current->size());
        }
    }
    std::signal(SIGABRT, SIG_DFL);
    std::raise(SIGABRT);
}

void run(const std::string &s) {
    g_current = &s;
    LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t *>(s.data()), s.size());
    g_current = nullptr;
}

void run_file(const std::filesystem::path &f) {
    std::ifstream in(f, std::ios::binary);
    run(std::string(std::istreambuf_iterator<char>(in), {}));
}

const char *const kTokens[] = {
    "\x1b", "\x1b[", "\x1b]", "\x1bP", "\x1b_", "\x1b^", "\x1bX", "\x1b\\", "\x07", "\x9c", "\xc2\x9c", "\x18", "\x1a",
    "\x1b[?1049h", "\x1b[?1049l", "\x1b[?2026h", "\x1b[?2026l", "\x1b[?7l", "\x1b[?7h", "\x1b[?6h", "\x1b[r", "\x1b[3;5r",
    "\x1b[2J", "\x1b[3J", "\x1b[K", "\x1b[1;1H", "\x1b[999;999H", "\x1b[L", "\x1b[M", "\x1b[@", "\x1b[P", "\x1b[X",
    "\x1b[S", "\x1b[T", "\x1b[5b", "\x1b[38;2;1;2;3m", "\x1b[4:3m", "\x1b[0m", "\x1b[?25l", "\x1b[ q", "\x1b[>c",
    "\x1b[6n", "\x1b[?u", "\x1b[>1u", "\x1b[18t", "\x1b[8;5;20t", "\x1b" "7", "\x1b" "8", "\x1b" "D", "\x1b" "M",
    "\x1b" "E", "\x1b" "c", "\x1b#8", "\x1b(0", "\x1b(B", "\x0e", "\x0f", "\x1b]0;title\x07", "\x1b]8;;http://x\x1b\\",
    "\x1b]8;;\x1b\\", "\x1b]52;c;aGk=\x07", "\x1b]52;c;?\x07", "\x1b]10;?\x07", "\x1b]4;1;rgb:ff/00/00\x07",
    "\x1b]133;A\x07", "\x1b]133;D;1\x07", "\x1b]7;file:///tmp\x07", "\x1bP+q544e\x1b\\", "\x1bP$qm\x1b\\",
    "\x1bPq#0;2;100;0;0#0~~@@\x1b\\", "\x1b_Ga=T,f=24,s=1,v=1;AAAA\x1b\\", "\x1b_Ga=d\x1b\\", "\x1b]1337;File=inline=1:AAAA\x07",
    "\r", "\n", "\b", "\t", "\x7f", "\x05", " ", "a", "Z", "0", ";", ":", "?", "$", "\xc3\xa9", "\xc3", "\xa9",
    "\xe4\xb8\xad", "\xe4\xb8", "\xf0\x9f\x98\x80", "\xf0\x9f", "\xcc\x81", "\xe2\x80\x8d", "\xef\xb8\x8f", "\xed\xa0\x80",
    "\xe0\x80", "\xc0\xaf", "\xff", "\x80", "\xc2\x85", "\xe2\x9c\x93", "\xc3\x9c",
};

}  // namespace

int main(int argc, char **argv) {
    std::signal(SIGABRT, on_abort);
    std::size_t files = 0;
    for (int i = 1; i < argc; ++i) {
        const std::filesystem::path p = argv[i];
        if (std::filesystem::is_directory(p)) {
            for (const auto &e : std::filesystem::recursive_directory_iterator(p))
                if (e.is_regular_file()) { run_file(e.path()); ++files; }
        } else {
            run_file(p);
            ++files;
        }
    }
    std::mt19937 rng(0x70E);
    const int n = argc > 1 ? 0 : 3000;
    for (int t = 0; t < n; ++t) {
        std::string s;
        for (int k = static_cast<int>(rng() % 3); k > 0; --k) s += static_cast<char>(rng());   // the targets' header bytes
        const int tokens = 1 + static_cast<int>(rng() % 120);
        for (int k = 0; k < tokens; ++k) {
            if (rng() % 16 == 0) s += static_cast<char>(rng());
            else s += kTokens[rng() % std::size(kTokens)];
            if (rng() % 64 == 0) s += std::string(rng() % 2000, static_cast<char>('A' + rng() % 26));
        }
        run(s);
    }
    std::printf("replayed %zu files and %d generated inputs: ok\n", files, n);
    return 0;
}
