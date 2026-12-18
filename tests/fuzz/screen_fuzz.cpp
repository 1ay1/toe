// SPDX-License-Identifier: LGPL-2.0-or-later
//
// libFuzzer target: the whole terminal model (parser -> Screen::apply, every
// CSI/OSC/DCS/APC handler, scroll regions, alternate screen, wide glyphs,
// reflow, graphics). The input is a script: each op byte either resizes the
// screen (to sizes from the next bytes, 1x1 included) or feeds the next
// bytes as program output. After every op the model's invariants must hold;
// under ASan/UBSan any bad cell write or overflow is a crash.

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
    using namespace toe;
    fuzz::Reader r{data, size};
    term::Config cfg;
    cfg.scrollback_lines = 1 + r.byte() % 64;
    const Extent start{1 + r.byte() % 100, 1 + r.byte() % 40};
    term::Model m{cfg, start};
    m.screen.set_graphics_quota(std::size_t{1} << 20);
    int ops = 0;
    while (r.n > 0 && ops++ < 4096) {
        const std::uint8_t op = r.byte();
        if (op < 6) {
            term::resize(m, Extent{1 + r.byte() % 120, 1 + r.byte() % 48});
        } else {
            (void)term::feed_output(m, r.take(op), ops);
        }
        fuzz::check_model(m);
    }
    return 0;
}
