// SPDX-License-Identifier: LGPL-2.0-or-later
//
// toe's side of the differential test (tools/vtdiff): the same records as
// the vte oracle, cut at the same chunk boundaries, printed in the same token
// language (see oracle/src/main.rs). Header-only: built by run.py with
//   c++ -std=c++23 -O2 -I include tools/vtdiff/toe_trace.cpp

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "toe/vt/parser.hpp"

using namespace toe::vt;

namespace {

std::string hex(std::string_view s) {
    static const char *d = "0123456789abcdef";
    std::string o;
    for (const unsigned char c : s) { o += d[c >> 4]; o += d[c & 15]; }
    return o;
}

struct T {
    std::string out;
    char b[32];
    void cp(char32_t c) { std::snprintf(b, sizeof b, "P%x ", static_cast<unsigned>(c)); out += b; }
    void operator()(const Action &a) {
        std::visit([&](auto &&x) {
            using X = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<X, Print>) cp(x.cp);
            else if constexpr (std::is_same_v<X, PrintRun>) for (const char c : x.text) cp(static_cast<unsigned char>(c));
            else if constexpr (std::is_same_v<X, Execute>) { std::snprintf(b, sizeof b, "X%x ", x.byte); out += b; }
            else if constexpr (std::is_same_v<X, CsiDispatch>) {
                out += 'C';
                out += x.private_marker ? x.marker : '-';
                out += '|';
                if (x.params.empty()) out += '0';   // vte reports a lone default 0
                for (std::size_t i = 0; i < x.params.size(); ++i) {
                    if (i) out += x.sub[i] ? ':' : ';';
                    out += std::to_string(x.params[i]);
                }
                std::snprintf(b, sizeof b, "|%s|%02x ", hex(x.intermediates).c_str(), static_cast<unsigned char>(x.final));
                out += b;
            } else if constexpr (std::is_same_v<X, EscDispatch>) {
                std::snprintf(b, sizeof b, "E%s|%02x ", hex(x.intermediates).c_str(), static_cast<unsigned char>(x.final));
                out += b;
            } else if constexpr (std::is_same_v<X, OscDispatch>) {
                out += x.bel ? "O1:" : "O0:";
                out += hex(x.data) + ' ';
            } else if constexpr (std::is_same_v<X, DcsDispatch>) {
                std::string k;   // the intermediates and final, as vte's hook sees them
                for (const char c : x.prefix) if (static_cast<unsigned char>(c) < 0x30 || static_cast<unsigned char>(c) > 0x3f) k += c;
                out += 'D' + hex(k) + ':' + hex(x.data) + ' ';
            } else if constexpr (std::is_same_v<X, ApcDispatch>) {
                out += "A:" + hex(x.data) + ' ';
            }
        }, a);
    }
};

}  // namespace

int main() {
    std::freopen(nullptr, "rb", stdin);
    const std::vector<unsigned char> all{std::istreambuf_iterator<char>(std::cin), {}};
    const auto u32at = [&](std::size_t i) {
        return static_cast<std::uint32_t>(all[i] | all[i + 1] << 8 | all[i + 2] << 16 | static_cast<std::uint32_t>(all[i + 3]) << 24);
    };
    std::size_t at = 0;
    while (at + 4 <= all.size()) {
        const std::size_t n = u32at(at);
        const char *rec = reinterpret_cast<const char *>(all.data() + at + 4);
        std::uint32_t seed = u32at(at + 4 + n);
        at += 8 + n;
        Parser p;
        T t;
        for (std::size_t i = 0; i < n;) {
            seed = seed * 1664525u + 1013904223u;
            const std::size_t j = std::min(n, i + 1 + (seed >> 16) % 13);
            p.feed(std::span<const char>{rec + i, j - i}, t);
            i = j;
        }
        if (!t.out.empty()) t.out.pop_back();
        std::fwrite(t.out.data(), 1, t.out.size(), stdout);
        std::fputc('\n', stdout);
    }
}
