// SPDX-License-Identifier: LGPL-2.0-or-later
//
// Shared by the fuzz targets: a byte reader, the action tracer, the model's
// invariants, and a hard failure that libFuzzer records as a crash (with the
// input that caused it).

#ifndef TOE_FUZZ_COMMON_HPP
#define TOE_FUZZ_COMMON_HPP

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <variant>

#include "toe/term/update.hpp"
#include "toe/vt/parser.hpp"

namespace fuzz {

[[noreturn]] inline void fail(const char *what) {
    std::fprintf(stderr, "fuzz invariant broken: %s\n", what);
    std::abort();
}
#define FUZZ_CHECK(c) ((c) ? void(0) : ::fuzz::fail(#c))

// Takes bytes off the front of the input; past the end it reads zeros.
struct Reader {
    const std::uint8_t *p;
    std::size_t n;
    std::uint8_t byte() { if (!n) return 0; --n; return *p++; }
    std::uint16_t u16() { return static_cast<std::uint16_t>(byte() | (byte() << 8)); }
    std::string_view take(std::size_t k) {
        k = k < n ? k : n;
        const std::string_view s{reinterpret_cast<const char *>(p), k};
        p += k;
        n -= k;
        return s;
    }
    std::string_view rest() { return take(n); }
};

// Every action as text (a run of text prints a code point at a time, so the
// parser's batching never shows); nothing printed may be a C1, a surrogate
// or past U+10FFFF.
struct Tracer {
    std::string out;
    void cp(char32_t c) {
        FUZZ_CHECK(!(c >= 0x80 && c < 0xA0) && !(c >= 0xD800 && c < 0xE000) && c <= 0x10FFFF);
        out += 'P';
        out += std::to_string(static_cast<unsigned>(c));
        out += ' ';
    }
    void operator()(const toe::vt::Action &a) {
        using namespace toe::vt;
        std::visit([&](auto &&x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Print>) cp(x.cp);
            else if constexpr (std::is_same_v<T, PrintRun>) {
                for (const char c : x.text) {
                    FUZZ_CHECK(static_cast<unsigned char>(c) >= 0x20 && static_cast<unsigned char>(c) < 0x7F);
                    cp(static_cast<unsigned char>(c));
                }
            } else if constexpr (std::is_same_v<T, Execute>) out += "X" + std::to_string(x.byte) + ' ';
            else if constexpr (std::is_same_v<T, CsiDispatch>) {
                FUZZ_CHECK(x.params.size() == x.sub.size() && x.intermediates.size() <= Parser::kMaxIntermediates);
                out += "C";
                out += x.marker ? x.marker : '-';
                for (std::size_t i = 0; i < x.params.size(); ++i) {
                    FUZZ_CHECK(x.params[i] >= 0 && x.params[i] <= 65535);
                    out += x.sub[i] ? ':' : ';';
                    out += std::to_string(x.params[i]);
                }
                out += '|';
                out += x.intermediates;
                out += x.final;
                out += ' ';
            } else if constexpr (std::is_same_v<T, EscDispatch>) {
                FUZZ_CHECK(x.intermediates.size() <= Parser::kMaxIntermediates);
                out += "E" + std::string(x.intermediates) + x.final + ' ';
            } else if constexpr (std::is_same_v<T, OscDispatch>) out += (x.bel ? "O7[" : "O[") + std::string(x.data) + "] ";
            else if constexpr (std::is_same_v<T, DcsDispatch>) {
                FUZZ_CHECK(x.prefix.size() <= Parser::kMaxDcsPrefix + 1);
                out += "D[" + std::string(x.prefix) + "|" + std::string(x.data) + "] ";
            } else if constexpr (std::is_same_v<T, ApcDispatch>) out += "A[" + std::string(x.data) + "] ";
        }, a);
    }
};

// What a terminal must still be true about itself, whatever it was fed.
inline void check_model(const toe::term::Model &m) {
    using namespace toe;
    const Extent sz = m.screen.size();
    const Pos cur = m.screen.cursor();
    FUZZ_CHECK(cur.row.get() >= 0 && cur.row.get() < sz.rows);
    FUZZ_CHECK(cur.col.get() >= 0 && cur.col.get() <= sz.cols);
    FUZZ_CHECK(m.screen.history_rows() >= 0);
    FUZZ_CHECK(m.screen.total_rows() >= sz.rows);
    for (std::int32_t r = 0; r < sz.rows; ++r) {
        const auto row = m.screen.row(Row{r});
        FUZZ_CHECK(static_cast<std::int32_t>(row.size()) == sz.cols);
        for (std::size_t c = 0; c < row.size(); ++c) {
            // a wide glyph's lead is followed by its spacer (except in the last
            // column), and a spacer always has its lead: no half glyphs
            if (row[c].width == 2 && c + 1 < row.size()) FUZZ_CHECK(row[c + 1].width == 0);
            if (row[c].width == 0) FUZZ_CHECK(c > 0 && row[c - 1].width == 2);
            FUZZ_CHECK(row[c].width <= 2);
        }
    }
    (void)m.screen.text_between_abs(0, m.screen.total_rows());
}

}  // namespace fuzz

#endif  // TOE_FUZZ_COMMON_HPP
