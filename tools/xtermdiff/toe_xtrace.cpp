// SPDX-License-Identifier: MIT
//
// toe's side of tools/xtermdiff: plays each case of a case file on a fresh
// terminal and asks it what driver.py asks xterm -- the cursor position
// report (CSI 6n) and every cell, one DECRQCRA each with XTCHECKSUM 19 (not
// negated, no attributes, the full code point) -- answered by toe's own
// handlers, as a program would read them.
//
//   toe_xtrace <cases.bin> <cols> <rows>   > results
//
// cases.bin: each case a little-endian u32 length and that many bytes.

#include "toe/term/update.hpp"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <variant>

namespace {

std::string replies(toe::term::Model &m, std::string_view bytes) {
    std::string r;
    for (const auto &c : toe::term::feed_output(m, bytes))
        if (const auto *w = std::get_if<toe::WriteChild>(&c)) r += w->bytes;
    return r;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: toe_xtrace <cases.bin> <cols> <rows>\n");
        return 2;
    }
    std::ifstream f(argv[1], std::ios::binary);
    const std::string data{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    const int cols = std::atoi(argv[2]), rows = std::atoi(argv[3]);
    std::string queries;
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c)
            queries += "\x1b[" + std::to_string(r * cols + c + 1) + ";1;" + std::to_string(r + 1) + ';' +
                       std::to_string(c + 1) + ';' + std::to_string(r + 1) + ';' + std::to_string(c + 1) + "*y";
    std::string out;
    std::size_t i = 0;
    while (i + 4 <= data.size()) {
        std::uint32_t n = 0;
        for (int k = 3; k >= 0; --k) n = (n << 8) | static_cast<unsigned char>(data[i + static_cast<std::size_t>(k)]);
        i += 4;
        const std::string_view bytes = std::string_view(data).substr(i, n);
        i += n;
        toe::term::Config cfg;
        toe::term::Model m{cfg, toe::Extent{cols, rows}};
        (void)toe::term::feed_output(m, bytes);
        out += "CPR ";
        for (const char ch : replies(m, "\x1b[6n")) {
            if (ch == 0x1b) out += "\\e";
            else out += ch;
        }
        out += '\n';
        const std::string cells = replies(m, "\x1b[?6l\x1b[19#y" + queries);
        // each reply: ESC P Pid ! ~ XXXX ESC '\'
        std::size_t at = 0;
        int k = 0;
        while ((at = cells.find("!~", at)) != std::string::npos) {
            const std::size_t end = cells.find("\x1b\\", at);
            out += cells.substr(at + 2, end - at - 2);
            ++k;
            out += k % cols == 0 ? '\n' : ' ';
            at = end;
        }
        if (!out.empty() && out.back() == '\n') out.pop_back();
        out += "\n";
        out += '\0';
        out += '\n';
    }
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}
