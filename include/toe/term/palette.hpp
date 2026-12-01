// SPDX-License-Identifier: LGPL-2.0-or-later
//
// The 256-colour palette and Color -> Rgb resolution. SGR handling stays pure
// (the screen only records *which* colour, as a sum type); this is what turns
// that into concrete RGB, for a host that wants to draw the grid.

#ifndef TOE_TERM_PALETTE_HPP
#define TOE_TERM_PALETTE_HPP

#include <array>
#include <optional>
#include <variant>

#include "toe/core/types.hpp"
#include "toe/term/cell.hpp"

namespace toe::term {

class Palette {
public:
    // Build the standard xterm 256-colour table (16 base + 6x6x6 cube + grays).
    Palette();

    [[nodiscard]] Rgb by_index(std::uint8_t i) const noexcept { return table_[i]; }

    [[nodiscard]] Rgb default_fg() const noexcept { return fg_; }
    [[nodiscard]] Rgb default_bg() const noexcept { return bg_; }
    [[nodiscard]] Rgb cursor_color() const noexcept { return cursor_ ? *cursor_ : fg_; }

    // xterm's dynamic colours, by OSC number: 10 text fg, 11 text bg, 12 text
    // cursor, 13 pointer fg, 14 pointer bg, 15 Tek fg, 16 Tek bg, 17
    // highlight bg, 18 Tek cursor, 19 highlight fg. Unset ones follow the
    // text colours as xterm's do (pointer/Tek/highlight-fg = fg, the rest bg).
    [[nodiscard]] Rgb dynamic(int osc) const noexcept {
        switch (osc) {
        case 10: return fg_;
        case 11: return bg_;
        case 12: return cursor_color();
        default: break;
        }
        if (osc < 13 || osc > 19) return fg_;
        const auto &v = dyn_[static_cast<std::size_t>(osc - 13)];
        if (v) return *v;
        return (osc == 14 || osc == 16 || osc == 17) ? bg_ : fg_;
    }
    bool set_dynamic(int osc, std::optional<Rgb> c) noexcept {
        switch (osc) {
        case 10: return c ? set_default_fg(*c) : false;
        case 11: return c ? set_default_bg(*c) : false;
        case 12: return set_cursor_color(c);
        default: break;
        }
        if (osc < 13 || osc > 19) return false;
        auto &v = dyn_[static_cast<std::size_t>(osc - 13)];
        if (v == c) return false;
        v = c;
        return true;
    }

    // xterm special colours (OSC 5 / OSC 4 at 256+n): 0 bold, 1 underline,
    // 2 blink, 3 reverse, 4 italic. Unset: the text foreground.
    static constexpr int kSpecials = 5;
    [[nodiscard]] Rgb special(int n) const noexcept {
        if (n < 0 || n >= kSpecials) return fg_;
        return special_[static_cast<std::size_t>(n)].value_or(fg_);
    }
    [[nodiscard]] bool special_set(int n) const noexcept {
        return n >= 0 && n < kSpecials && special_[static_cast<std::size_t>(n)].has_value();
    }
    bool set_special(int n, std::optional<Rgb> c) noexcept {
        if (n < 0 || n >= kSpecials) return false;
        auto &v = special_[static_cast<std::size_t>(n)];
        if (v == c) return false;
        v = c;
        return true;
    }

    // Dynamic colour control (OSC 4/104, 10/11, 12/112). Setters return true
    // when the value actually changed, so a host can damage on change.
    bool set_index(std::uint8_t i, Rgb c) noexcept {
        if (table_[i] == c) return false;
        table_[i] = c;
        return true;
    }
    bool set_default_fg(Rgb c) noexcept { return assign(fg_, c); }
    bool set_default_bg(Rgb c) noexcept { return assign(bg_, c); }
    bool set_cursor_color(std::optional<Rgb> c) noexcept {
        if (cursor_ == c) return false;
        cursor_ = c;
        return true;
    }
    // Restore the built-in defaults (OSC 104/110/111/112 with no params).
    void reset() { *this = Palette{}; }
    bool reset_index(std::uint8_t i) noexcept { return set_index(i, Palette{}.by_index(i)); }

    // Resolve a terminal Color to concrete RGB. `is_fg` selects which default
    // to substitute for DefaultColor. Branch-on-index, not std::visit, so it
    // inlines into a caller's per-cell loop.
    [[nodiscard]] Rgb resolve(const Color &c, bool is_fg) const noexcept {
        switch (c.index()) {
        case 1: // IndexedColor
            return table_[c.as<IndexedColor>()->index];
        case 2: // TrueColor
            return c.as<TrueColor>()->rgb;
        default: // DefaultColor (0) or valueless
            return is_fg ? fg_ : bg_;
        }
    }

private:
    static bool assign(Rgb &dst, Rgb v) noexcept {
        if (dst == v) return false;
        dst = v;
        return true;
    }
    std::array<Rgb, 256> table_{};
    Rgb fg_{rgb(220, 220, 220)};
    Rgb bg_{rgb(23, 23, 28)};
    std::optional<Rgb> cursor_{}; // OSC 12; nullopt => follow fg
    std::array<std::optional<Rgb>, 7> dyn_{};      // OSC 13..19
    std::array<std::optional<Rgb>, kSpecials> special_{}; // OSC 5
};

} // namespace toe::term

#endif // TOE_TERM_PALETTE_HPP
