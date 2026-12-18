// SPDX-License-Identifier: MIT
//
// Grapheme clusters (UAX #29, extended) and the cells one takes -- what makes
// "e" + U+0301, a flag, a family emoji, a skin-toned thumb or a Devanagari
// conjunct ONE character on the grid, the way the user sees it (mode 2027,
// as kitty, Ghostty, WezTerm and foot do it).
//
// The screen keeps a cell's cluster as its base codepoint plus a marks
// sequence; `continues(cluster, cp)` says whether `cp` joins it, and
// `cluster_width(cluster)` what it then occupies.

#ifndef TOE_TERM_GRAPHEME_HPP
#define TOE_TERM_GRAPHEME_HPP

#include <cstdint>
#include <string_view>

#include "toe/term/grapheme_table.hpp"
#include "toe/term/width.hpp"

namespace toe::term::grapheme {

enum class Gb : std::uint8_t {
    Other, CR, LF, Control, Extend, ZWJ, RI, Prepend, SpacingMark, L, V, T, LV, LVT,
};
enum class InCB : std::uint8_t { None, Linker, Consonant, Extend };

struct Props {
    Gb   gb;
    bool ext_pict;
    InCB incb;
    bool emoji_pres;
};
[[nodiscard]] inline Props props(char32_t cp) noexcept {
    const std::uint8_t b = gtab::props_of(cp);
    return {static_cast<Gb>(b & 0x0F), (b & 0x10) != 0, static_cast<InCB>((b >> 5) & 3), (b & 0x80) != 0};
}

/// The rules' memory of what came before (GB9c, GB11, GB12/13).
struct State {
    Gb   prev = Gb::Control;   // as if after a control: the first cp always starts a cluster
    bool any = false;
    int  ri_run = 0;           // regional indicators just seen
    bool emoji_zwj = false;    // ExtPict Extend* ZWJ just seen
    bool in_ext_pict = false;  // inside ExtPict Extend*
    bool incb_linker = false;  // InCB Consonant [Extend Linker]* Linker [Extend Linker]* just seen
    bool incb_cons = false;    // inside InCB Consonant [Extend Linker]*

    /// Is there a boundary between what was fed and `cp`?
    [[nodiscard]] bool breaks_before(char32_t cp) const noexcept {
        if (!any) return true;                                               // GB1
        const Props c = props(cp);
        const Gb p = prev;
        if (p == Gb::CR && c.gb == Gb::LF) return false;                     // GB3
        if (p == Gb::Control || p == Gb::CR || p == Gb::LF) return true;     // GB4
        if (c.gb == Gb::Control || c.gb == Gb::CR || c.gb == Gb::LF) return true;   // GB5
        if (p == Gb::L && (c.gb == Gb::L || c.gb == Gb::V || c.gb == Gb::LV || c.gb == Gb::LVT)) return false;   // GB6
        if ((p == Gb::LV || p == Gb::V) && (c.gb == Gb::V || c.gb == Gb::T)) return false;   // GB7
        if ((p == Gb::LVT || p == Gb::T) && c.gb == Gb::T) return false;    // GB8
        if (c.gb == Gb::Extend || c.gb == Gb::ZWJ) return false;            // GB9
        if (c.gb == Gb::SpacingMark) return false;                           // GB9a
        if (p == Gb::Prepend) return false;                                  // GB9b
        if (c.incb == InCB::Consonant && incb_linker) return false;          // GB9c
        if (emoji_zwj && c.ext_pict) return false;                           // GB11
        if (p == Gb::RI && c.gb == Gb::RI && ri_run % 2 == 1) return false;  // GB12/13
        return true;                                                         // GB999
    }
    void feed(char32_t cp) noexcept {
        const Props c = props(cp);
        any = true;
        ri_run = c.gb == Gb::RI ? ri_run + 1 : 0;
        if (c.ext_pict) { in_ext_pict = true; emoji_zwj = false; }
        else if (c.gb == Gb::Extend && in_ext_pict) {}
        else if (c.gb == Gb::ZWJ && in_ext_pict) { emoji_zwj = true; in_ext_pict = false; }
        else { in_ext_pict = false; emoji_zwj = false; }
        if (c.incb == InCB::Consonant) { incb_cons = true; incb_linker = false; }
        else if (c.incb == InCB::Linker && incb_cons) incb_linker = true;
        else if (c.incb == InCB::Extend && incb_cons) {}
        else { incb_cons = false; incb_linker = false; }
        prev = c.gb;
    }
};

/// Can `cp` continue ANY cluster? Most codepoints can't -- they start one
/// whatever came before (a CJK flood is all of them): only marks, joiners,
/// indicators, jamo, conjunct consonants and pictographs (after a ZWJ) can.
/// (A cluster ending in a Prepend character takes anything; rare enough --
/// Arabic number signs -- to be left out of this fast test.)
[[nodiscard]] inline bool may_continue(char32_t cp) noexcept {
    if (cp >= 0x4E00 && cp <= 0x9FFF) return false;   // CJK Unified Ideographs: Other, every one
    const std::uint8_t b = gtab::props_of(cp);
    const auto gb = static_cast<Gb>(b & 0x0F);
    if ((b & 0x10) != 0 || ((b >> 5) & 3) == static_cast<std::uint8_t>(InCB::Consonant)) return true;
    return gb != Gb::Other && gb != Gb::Prepend && gb != Gb::Control && gb != Gb::CR && gb != Gb::LF;
}

/// may_continue(cp), and whether `cp` is a Prepend (it starts a cluster that
/// takes whatever follows, GB9b), from one table read: what a run of text
/// must know of each codepoint before it may write it in bulk.
struct Lead {
    bool may_continue;
    bool prepend;
};
[[nodiscard]] inline Lead lead_of(char32_t cp) noexcept {
    if (cp >= 0x4E00 && cp <= 0x9FFF) return {false, false};
    const std::uint8_t b = gtab::props_of(cp);
    const auto gb = static_cast<Gb>(b & 0x0F);
    if ((b & 0x10) != 0 || ((b >> 5) & 3) == static_cast<std::uint8_t>(InCB::Consonant)) return {true, false};
    if (gb == Gb::Prepend) return {false, true};
    return {gb != Gb::Other && gb != Gb::Control && gb != Gb::CR && gb != Gb::LF, false};
}

/// Does `cp` continue the cluster `base` + `marks`?
[[nodiscard]] inline bool continues(char32_t base, std::u32string_view marks, char32_t cp) noexcept {
    State s;
    s.feed(base);
    for (const char32_t m : marks) s.feed(m);
    return !s.breaks_before(cp);
}

/// The cells a cluster takes: its base's width, except that VS16 asks for an
/// emoji's wide picture (2) and VS15 for its narrow text glyph (1), on the
/// characters that have both forms (and a keycap's digit). The marks never
/// add width: a family is the 2 cells of its first person, a conjunct the
/// cells of its first consonant. A cluster led by Prepend characters is as
/// wide as what they prefix (U+0600 + a digit: the digit's one cell), and a
/// lone one -- nothing printed after it yet -- holds the one cell it took.
[[nodiscard]] inline int cluster_width(char32_t base, std::u32string_view marks) noexcept {
    if (base >= 0x600 && props(base).gb == Gb::Prepend) {
        std::size_t i = 0;
        while (i < marks.size() && props(marks[i]).gb == Gb::Prepend) ++i;
        if (i == marks.size()) {
            const int own = codepoint_width(base);
            return own > 0 ? own : 1;
        }
        // the prefixed base: its own width, VS16/VS15 applied by the same rule
        const int w = cluster_width(marks[i], marks.substr(i + 1));
        return w > 0 ? w : 1;
    }
    int w = codepoint_width(base);
    if (w == 0) return 0;
    const Props b = props(base);
    if (b.ext_pict || (base >= U'0' && base <= U'9') || base == U'#' || base == U'*')
        for (const char32_t m : marks) {
            if (m == 0xFE0F) return 2;
            if (m == 0xFE0E) return 1;
        }
    return w;
}

} // namespace toe::term::grapheme

#endif // TOE_TERM_GRAPHEME_HPP
