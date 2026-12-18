// SPDX-License-Identifier: LGPL-2.0-or-later
//
// libFuzzer target: the relay framing (toe/vt/sequence.hpp) a multiplexer
// cuts a child's stream with. A sequence's length never changes as more
// bytes arrive: every prefix shorter than it is "incomplete" (0) and every
// longer one gives the same length -- so a stream read in any pieces is cut
// in the same places. The CSI splitters and is_query never read out of
// bounds.

#include <string>

#include "fuzz_common.hpp"
#include "toe/vt/sequence.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
    using namespace toe::vt;
    const std::string_view s{reinterpret_cast<const char *>(data), size};
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\x1b') continue;
        const std::string_view rest = s.substr(i);
        const std::size_t len = sequence_length(rest);
        FUZZ_CHECK(len <= rest.size());
        if (len == 0) {
            // incomplete: so is every prefix
            for (std::size_t k = 0; k < rest.size() && k < 64; ++k) FUZZ_CHECK(sequence_length(rest.substr(0, k)) == 0);
            continue;
        }
        FUZZ_CHECK(len >= 1);
        // A prefix may not know yet (a sequence ended by the bytes after it --
        // ESC ESC, a CSI broken by a control, a string abandoned by ESC + x --
        // is only known once they're there), but it never gives a WRONG
        // length; and the whole stream gives this one.
        if (len <= 600)
            for (std::size_t k = 0; k <= len + 8 && k <= rest.size(); ++k) {
                const std::size_t got = sequence_length(rest.substr(0, k));
                FUZZ_CHECK(got == 0 || got == len);
                FUZZ_CHECK(k >= len || got == 0);
            }
        const std::string_view seq = rest.substr(0, len);
        if (is_csi(seq)) {
            const Csi c = split_csi(seq);
            for (std::size_t n = 0; n < 4; ++n) (void)param(c.params, n);
        }
        (void)is_query(seq);
        (void)incomplete_utf8_tail(seq);
    }
    FUZZ_CHECK(incomplete_utf8_tail(s) <= 3);
    return 0;
}
