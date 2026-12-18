// SPDX-License-Identifier: LGPL-2.0-or-later
//
// libFuzzer target: the VT parser. For any input, the actions are the same
// fed whole, fed at random cuts, and fed a byte at a time -- every fast path
// (ASCII run, C0, one-pass CSI, UTF-8 run, string payload run) must be
// exactly the state machine -- and nothing printed is a C1, a surrogate or
// out of range; params stay in range; intermediates and prefixes stay capped.
// Small string limits (from the first byte) put the oversize path in reach.
//
//   cmake -DTOE_FUZZ=ON (clang)   ./parser_fuzz -dict=tests/fuzz/vt.dict corpus/

#include <random>
#include <vector>

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
    fuzz::Reader r{data, size};
    const std::size_t lim = 1 + (std::size_t{r.byte()} << 4);   // 1 .. 4081 bytes
    const std::uint32_t seed = r.byte();
    const std::string_view in = r.rest();

    toe::vt::StringLimits L;
    L.osc = L.dcs = L.apc = lim;

    const auto run = [&](auto &&cuts) {
        toe::vt::Parser p;
        p.set_limits(L);
        fuzz::Tracer t;
        std::size_t at = 0;
        for (const std::size_t c : cuts) {
            p.feed(std::span<const char>{in.data() + at, c - at}, t);
            at = c;
        }
        p.feed(std::span<const char>{in.data() + at, in.size() - at}, t);
        return t.out;
    };

    const std::string whole = run(std::vector<std::size_t>{});
    std::mt19937 rng{seed};
    std::vector<std::size_t> cuts;
    for (std::size_t i = 1; i < in.size(); ++i)
        if (rng() % 7 == 0) cuts.push_back(i);
    FUZZ_CHECK(run(cuts) == whole);
    if (in.size() <= 4096) {
        cuts.clear();
        for (std::size_t i = 1; i < in.size(); ++i) cuts.push_back(i);
        FUZZ_CHECK(run(cuts) == whole);
    }
    return 0;
}
