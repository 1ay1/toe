// SPDX-License-Identifier: MIT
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

    // The 256-slot table as built: toe's 16 ANSI colours, the 6x6x6 cube and
    // the grey ramp. Slots 16-255 reset to these.
    [[nodiscard]] static Rgb builtin(std::uint8_t i) noexcept;

    // --- what an embedder reads --------------------------------------------
    // Every accessor returns the colour in EFFECT: the configured base unless
    // the app (OSC 4/10/11/12/17/19) set its own.
    //   16 ANSI + 240 cube/grey  by_index(i)
    //   text fg / bg             default_fg() / default_bg()
    //   cursor                   cursor()        (nullopt: draw with fg; cursor_color() resolves it)
    //   selection bg / fg        selection_bg() / selection_fg()  (nullopt: host's own choice)
    // overridden(osc) / index_overridden(i) say whether the app's value
    // differs from the configured one. Screen::palette_epoch() bumps on any change.
    [[nodiscard]] Rgb by_index(std::uint8_t i) const noexcept { return table_[i]; }

    [[nodiscard]] Rgb default_fg() const noexcept { return fg_; }
    [[nodiscard]] Rgb default_bg() const noexcept { return bg_; }
    [[nodiscard]] Rgb cursor_color() const noexcept { return cursor_ ? *cursor_ : fg_; }
    [[nodiscard]] std::optional<Rgb> cursor() const noexcept { return cursor_; }
    [[nodiscard]] std::optional<Rgb> selection_bg() const noexcept { return dyn_[17 - 13]; }
    [[nodiscard]] std::optional<Rgb> selection_fg() const noexcept { return dyn_[19 - 13]; }

    // The configured base: what resets (OSC 104/110-119, RIS) restore.
    // Setting it also makes it current, dropping any app override.
    void set_base(const std::array<Rgb, 16> &ansi, Rgb fg, Rgb bg, std::optional<Rgb> cursor,
                  std::optional<Rgb> selection_bg, std::optional<Rgb> selection_fg) noexcept {
        base_ansi_ = ansi;
        base_fg_ = fg;
        base_bg_ = bg;
        base_cursor_ = cursor;
        base_dyn_ = {};
        base_dyn_[17 - 13] = selection_bg;
        base_dyn_[19 - 13] = selection_fg;
        reset();
    }
    // Base fg/bg plus the current 16 slots as the base ANSI colours; the
    // configured cursor and selection colours are kept.
    void set_base_fg_bg(Rgb fg, Rgb bg) noexcept {
        for (std::size_t i = 0; i < 16; ++i) base_ansi_[i] = table_[i];
        base_fg_ = fg;
        base_bg_ = bg;
        fg_ = fg;
        bg_ = bg;
    }
    [[nodiscard]] Rgb base_index(std::uint8_t i) const noexcept { return i < 16 ? base_ansi_[i] : builtin(i); }
    [[nodiscard]] Rgb base_fg() const noexcept { return base_fg_; }
    [[nodiscard]] Rgb base_bg() const noexcept { return base_bg_; }
    [[nodiscard]] std::optional<Rgb> base_cursor() const noexcept { return base_cursor_; }
    [[nodiscard]] bool index_overridden(std::uint8_t i) const noexcept { return table_[i] != base_index(i); }
    // OSC 10..19: whether the effective value differs from the configured one.
    [[nodiscard]] bool overridden(int osc) const noexcept {
        switch (osc) {
        case 10: return fg_ != base_fg_;
        case 11: return bg_ != base_bg_;
        case 12: return cursor_ != base_cursor_;
        default: break;
        }
        if (osc < 13 || osc > 19) return false;
        const auto k = static_cast<std::size_t>(osc - 13);
        return dyn_[k] != base_dyn_[k];
    }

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
    // Back to the configured base (RIS): every slot, fg/bg, cursor, the
    // dynamic colours; specials unset. The base itself is kept.
    void reset() noexcept {
        reset_indices();
        fg_ = base_fg_;
        bg_ = base_bg_;
        cursor_ = base_cursor_;
        dyn_ = base_dyn_;
        special_ = {};
    }
    // OSC 104 with no params: the 256 slots only.
    void reset_indices() noexcept {
        for (int i = 0; i < 256; ++i) table_[static_cast<std::size_t>(i)] = base_index(static_cast<std::uint8_t>(i));
    }
    bool reset_index(std::uint8_t i) noexcept { return set_index(i, base_index(i)); }
    // OSC 110..119 (by the colour's number, 10..19).
    bool reset_dynamic(int osc) noexcept {
        switch (osc) {
        case 10: return set_default_fg(base_fg_);
        case 11: return set_default_bg(base_bg_);
        case 12: return set_cursor_color(base_cursor_);
        default: break;
        }
        if (osc < 13 || osc > 19) return false;
        return set_dynamic(osc, base_dyn_[static_cast<std::size_t>(osc - 13)]);
    }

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
    // The configured base the resets restore.
    std::array<Rgb, 16> base_ansi_{};
    Rgb base_fg_{rgb(220, 220, 220)};
    Rgb base_bg_{rgb(23, 23, 28)};
    std::optional<Rgb> base_cursor_{};
    std::array<std::optional<Rgb>, 7> base_dyn_{};
};

} // namespace toe::term

#endif // TOE_TERM_PALETTE_HPP
