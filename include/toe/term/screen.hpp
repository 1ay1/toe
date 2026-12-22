// SPDX-License-Identifier: MIT
//
// The screen: a fixed grid of cells plus a cursor and the active pen. It is
// the reduction target for the parser's Action stream — `apply(Action)` is the
// one entry point that mutates terminal state. All indexing goes through
// bounds-checked accessors keyed on the strong Row/Col types, so an out-of-
// range or axis-swapped access is a logic error we can localize, not UB.

#ifndef TOE_TERM_SCREEN_HPP
#define TOE_TERM_SCREEN_HPP

#include <cmath>
#include <cstdint>
#include <set>
#include <optional>
#include <deque>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "toe/core/tea.hpp"
#include "toe/core/types.hpp"
#include "toe/input/mouse.hpp"
#include "toe/term/graphics.hpp"
#include "toe/term/cell.hpp"
#include "toe/term/palette.hpp"
#include "toe/term/linelog.hpp"
#include "toe/vt/parser.hpp"

namespace toe::term {

class Screen {
public:
    explicit Screen(Extent size);

    /// The smallest grid: two columns -- the room a double-width glyph needs
    /// (Alacritty's MIN_COLUMNS, for the same reason) -- and one row. A host
    /// asking for less (a pane dragged to a sliver) gets this; at one column
    /// a wide glyph has nowhere to go and reflow can't keep it whole.
    static constexpr std::int32_t kMinCols = 2;
    /// The largest grid. A host can ask for any size, so the screen bounds
    /// it: 4096 columns is a 16k-pixel-wide window at a 4-pixel font, past
    /// any real display. The bound is what makes every size computed from
    /// the grid fit its type: a logical line of history spans at most
    /// (kMaxHistory + kMaxRows) rows of kMaxCols cells, which must fit the
    /// log's 32-bit line length (static_assert below), and a row index fits
    /// a 16-bit protocol field (SGR mouse, DECRQCRA).
    static constexpr std::int32_t kMaxCols = 4096;
    static constexpr std::int32_t kMaxRows = 4096;
    /// The largest scrollback, in lines (set_max_history clamps to it).
    static constexpr std::size_t kMaxHistory = 1'000'000;
    [[nodiscard]] static constexpr Extent fit_size(Extent s) noexcept {
        return Extent{s.cols < kMinCols ? kMinCols : s.cols > kMaxCols ? kMaxCols : s.cols,
                      s.rows < 1 ? 1 : s.rows > kMaxRows ? kMaxRows : s.rows};
    }

    // Resize the grid, preserving overlapping content (top-left anchored).
    void resize(Extent size);
    // Resize, protecting the shell's prompt: live rows from absolute row
    // `keep_from` down to the cursor are CROPPED to the new width instead of
    // rewrapped, so they keep their exact row count. A shell redraws its prompt
    // on SIGWINCH by moving up the number of rows IT printed and erasing --
    // rewrapping those rows first made it land wrong and leave stale prompt
    // rows behind (the "prompt duplicates / blank lines pile up on resize"
    // bug). The shell erases and repaints them at the new width anyway.
    // -1: no protection (no shell integration, or not at a prompt).
    // `to_end`: crop every live row from `keep_from` down, not just to the
    // cursor -- an inline program's live region (term::resize) redraws all
    // of its rows by count, the ones below its cursor too.
    void resize(Extent size, std::int64_t keep_from, bool to_end = false);
    // Remove the live rows [abs_from, abs_to) -- only if every one is blank and
    // all are above the cursor -- pulling everything below up by that many (the
    // cursor with it). For a shell that redrew its prompt LOWER than it was (a
    // resize racing the redraw): the blank rows it left behind are not content.
    // Returns how many rows went.
    std::int32_t collapse_blank_rows(std::int64_t abs_from, std::int64_t abs_to);
    // Where an absolute row from BEFORE the last resize is now (-1 if it was
    // dropped off the top of the scrollback). For anything that stores
    // absolute rows (command marks, bookmarks) to follow the rewrap.
    [[nodiscard]] std::int64_t remap_abs_after_resize(std::int64_t old_abs) const noexcept {
        if (old_abs < 0 || reflow_map_.empty()) return old_abs;
        if (static_cast<std::size_t>(old_abs) >= reflow_map_.size())
            return reflow_map_.back() < 0 ? -1 : reflow_map_.back() + (old_abs - static_cast<std::int64_t>(reflow_map_.size()) + 1);
        return reflow_map_[static_cast<std::size_t>(old_abs)];
    }

    // Scrollback capacity: max lines retained above the visible grid.
    // Reallocates the ring (and so drops any history beyond the new cap), so
    // set it once at startup rather than per frame.
    void set_max_history(std::size_t lines);
    [[nodiscard]] std::size_t max_history() const noexcept { return max_history_; }
    /// Tests: take history zero-copy (freeze the row ring's arena) on EVERY
    /// resize, not only when much of the ring is history, so the in-place
    /// path is exercised by every case.
    void set_freeze_always(bool on) noexcept { freeze_always_ = on; }
    /// History beyond a small spare of rows leaves the row ring for the line
    /// log as it scrolls off (packed there, ~1 byte a cell), so the ring --
    /// what every new line is written into -- stays small enough to be
    /// cached. On by default; tests turn it off (before any output) to check
    /// that it changes nothing a host can see. `adapt`: narrow output (a
    /// few cells a row: `yes`, counters) is cheaper kept in a ring sized for
    /// the whole cap -- each recycled row clears a few cells, where the log
    /// pays per line -- so the ring grows for it, and shrinks back (spilling)
    /// once the rows it recycles are mostly wide.
    void set_history_spill(bool on, std::size_t spare = kHistorySpare, bool adapt = true);
    static constexpr std::size_t kHistorySpare = 256;
    /// History rows the row ring holds before spilling (the rest is the
    /// log's): the spare, or the whole cap while grown for narrow output.
    [[nodiscard]] std::size_t ring_history_capacity() const noexcept { return ring_spare(); }
    /// Heap bytes the history spilled out of the ring takes (the line log's
    /// arenas and tables; see LineLog::bytes_used).
    [[nodiscard]] std::size_t log_bytes() const noexcept { return log_.bytes_used(); }
    /// Bring history rows down into spare screen rows on a resize (see
    /// Config::pull_history_on_resize). Off for a pty that repaints the viewport.
    void set_pull_history_on_resize(bool on) noexcept { pull_history_ = on; }

    [[nodiscard]] Extent size() const noexcept { return size_; }
    [[nodiscard]] Pos cursor() const noexcept { return cursor_; }

    // Read-only access to a row's cells, for the renderer. When scrolled back,
    // the top rows come from history; the request is always in viewport
    // coordinates (row 0 = top of the visible area).
    [[nodiscard]] std::span<const Cell> row(Row r) const;

    // --- scrollback --------------------------------------------------------
    // How many history rows exist above the live view.
    [[nodiscard]] std::int32_t history_rows() const noexcept {
        return static_cast<std::int32_t>(hist_rows());
    }
    // Current scroll position: 0 = live (bottom), up to history_rows().
    [[nodiscard]] std::int32_t scroll_offset() const noexcept { return scroll_offset_; }
    // Scroll by `delta` rows (positive = up/into history). Clamped.
    void scroll(std::int32_t delta);
    // Jump back to the live view.
    void scroll_to_bottom();
    // Scroll so absolute row `abs_row` sits `margin` rows below the viewport
    // top (0 = at the very top). Used to jump to a command block's prompt.
    // Clamps to the valid scroll range.
    void scroll_to_abs_row(std::int64_t abs_row, std::int32_t margin = 1);
    // True when the cursor is within the currently-visible region.
    [[nodiscard]] bool cursor_visible() const noexcept { return scroll_offset_ == 0; }

    // --- scroll marks (command minimap) ------------------------------------
    // A shell command's footprint in scrollback, for the renderer's command
    // minimap rail. `start`/`end` are ABSOLUTE rows [start, end); status colours
    // the segment. The host (or the Model) refreshes these from the OSC-133
    // command log whenever it changes — the renderer just reads them.
    enum class MarkStatus : std::uint8_t { running, ok, failed };
    struct ScrollMark {
        std::int64_t start = 0;
        std::int64_t end = 0;
        MarkStatus status = MarkStatus::ok;
        bool focused = false; // the command the block-nav / flyout jumped to
        constexpr bool operator==(const ScrollMark &) const = default;
    };
    void set_scroll_marks(std::vector<ScrollMark> marks) {
        if (marks != scroll_marks_) { scroll_marks_ = std::move(marks); touch(); }
    }
    [[nodiscard]] const std::vector<ScrollMark> &scroll_marks() const noexcept {
        return scroll_marks_;
    }
    // The focused command block's absolute-row span [start,end) (from a jump),
    // so the renderer can draw a gutter bar on those rows marking "you are
    // here". {-1,-1} = no focus. The Model sets this alongside the marks.
    void set_focused_span(std::int64_t start, std::int64_t end) noexcept {
        if (focused_start_ != start || focused_end_ != end) {
            focused_start_ = start; focused_end_ = end; touch();
        }
    }
    [[nodiscard]] std::int64_t focused_span_start() const noexcept { return focused_start_; }
    [[nodiscard]] std::int64_t focused_span_end() const noexcept { return focused_end_; }
    // The absolute row the pointer is hovering on the rail (-1 = none). The
    // renderer brightens the segment under it. Host sets it from mouse-move.
    void set_rail_hover(std::int64_t abs_row) noexcept {
        if (rail_hover_row_ != abs_row) { rail_hover_row_ = abs_row; touch(); }
    }
    [[nodiscard]] std::int64_t rail_hover_row() const noexcept { return rail_hover_row_; }

    // --- modes -------------------------------------------------------------
    // Whether the text cursor should be drawn (DECTCEM, CSI ?25 h/l).
    [[nodiscard]] bool cursor_shown() const noexcept { return cursor_shown_; }

    // Cursor shape (DECSCUSR, CSI Ps SP q). `blink` is the app's requested
    // blink state; a host that drives its own blink timing may ignore it.
    enum class CursorShape { block, underline, bar };
    struct CursorStyle {
        CursorShape shape{CursorShape::block};
        bool blink{true};
        constexpr auto operator<=>(const CursorStyle &) const = default;
    };
    [[nodiscard]] CursorStyle cursor_style() const noexcept { return cursor_style_; }
    // Set the cursor shape/blink. Apps override this live via DECSCUSR; the host
    // uses it to apply the configured default (initial value, and on a config
    // reload). Touches the screen so the change is drawn.
    void set_cursor_style(CursorStyle st) noexcept {
        if (st != cursor_style_) { cursor_style_ = st; touch(); }
    }

    // --- IME preedit (composition) -----------------------------------------
    // The in-progress composition string shown inline at the cursor before the
    // host commits it (dead keys, compose sequences, CJK/emoji IME). The host
    // sets it as it changes and clears it on commit; the renderer overlays it.
    void set_preedit(std::string utf8, int cursor_cells = -1) {
        if (preedit_ != utf8 || preedit_cursor_ != cursor_cells) {
            preedit_ = std::move(utf8);
            preedit_cursor_ = cursor_cells; // -1 => caret at end of the string
            touch();
        }
    }
    [[nodiscard]] std::string_view preedit() const noexcept { return preedit_; }
    [[nodiscard]] int preedit_cursor() const noexcept { return preedit_cursor_; }

    // --- DEC line attributes (ESC # 3/4/5/6) -------------------------------
    // Per-row rendition: normal, double-width, or the top/bottom half of a
    // double-height line. The renderer scales the row's glyphs accordingly.
    // line_attr() takes a VIEWPORT row (history rows read as normal);
    // grid_line_attr() a grid row, as the cursor addresses them.
    enum class LineAttr : std::uint8_t { normal, double_width, double_top, double_bottom };
    [[nodiscard]] LineAttr line_attr(std::int32_t vrow) const noexcept;
    [[nodiscard]] LineAttr grid_line_attr(std::int32_t row) const noexcept;
    void set_line_attr(std::int32_t row, LineAttr a);

    // --- Kitty keyboard protocol -------------------------------------------
    // Progressive-enhancement flags, as a bitset (kitty spec):
    //   1 disambiguate escape codes, 2 report event types (press/repeat/release),
    //   4 report alternate keys, 8 report all keys as escape codes,
    //   16 report associated text. The active flags are the top of a stack the
    //   app pushes/pops so nested programs restore cleanly.
    enum KittyFlags : std::uint8_t {
        KittyDisambiguate = 1,
        KittyReportEvents = 2,
        KittyReportAlternate = 4,
        KittyReportAllKeys = 8,
        KittyReportText = 16,
    };
    [[nodiscard]] std::uint8_t kitty_keyboard_flags() const noexcept {
        return kitty_stack_[on_alt_ ? 1 : 0].back();
    }
    /// A screen's whole flag stack, base first (`alt`: the alternate screen's).
    [[nodiscard]] const std::vector<std::uint8_t>& kitty_keyboard_stack(bool alt) const noexcept {
        return kitty_stack_[alt ? 1 : 0];
    }
    /// The tab stops (HTS/TBC), one flag per column: what a host carries to
    /// another terminal so a program's own stops survive the move.
    [[nodiscard]] const std::vector<bool>& tab_stops() const noexcept { return tab_stops_; }
    // --- xterm modifyOtherKeys (XTMODKEYS: CSI > 4 ; Pv m) -------------------
    // 0 off (the default), 1 or 2 (or 3): how modified keys are reported. Kept
    // as state so a multiplexer can tell the outer terminal what's in effect.
    [[nodiscard]] int modify_other_keys() const noexcept { return modify_other_keys_; }

    // --- dynamic colours (OSC 4/104, 10/11, 12/112) ------------------------
    // Recorded as data in the model; the renderer syncs its palette from these
    // each frame. `palette_epoch()` bumps on any change so the renderer knows
    // to re-pull cheaply. index<256 = a palette slot; the specials use tags.
    struct ColorEdit {
        enum class Target : std::uint8_t { index, fg, bg, cursor, all, dynamic, special, everything } target{};
        std::uint8_t index{0};        // index: palette slot; dynamic: OSC 13..19; special: 0..4
        bool reset{false};            // true => restore default (rgb ignored)
        Rgb rgb{};
    };
    [[nodiscard]] std::uint64_t palette_epoch() const noexcept { return palette_epoch_; }
    // The palette currently in effect, including every OSC 4/10/11/12 edit the
    // app has made. Colour QUERIES must be answered from this, not from the
    // built-in defaults.
    [[nodiscard]] const Palette &palette() const noexcept { return palette_; }
    // The embedder's colour scheme: the 16 ANSI colours, text fg/bg, and
    // optionally a cursor colour and selection bg/fg (xterm's highlight
    // colours, OSC 17/19). These become both the current colours and what
    // OSC 104, OSC 110-119 and RIS restore (slots 16-255 restore to the
    // xterm cube and grey ramp). Unset cursor/selection queries report the
    // configured colour when there is one. App overrides are dropped.
    // To draw, read palette(): see "what an embedder reads" in palette.hpp.
    void set_base_palette(const std::array<Rgb, 16> &ansi, Rgb fg, Rgb bg,
                          std::optional<Rgb> cursor = std::nullopt,
                          std::optional<Rgb> selection_bg = std::nullopt,
                          std::optional<Rgb> selection_fg = std::nullopt) {
        const bool same = palette_.base_fg() == fg && palette_.base_bg() == bg && [&] {
            for (std::uint8_t i = 0; i < 16; ++i)
                if (palette_.base_index(i) != ansi[i]) return false;
            return true;
        }();
        palette_.set_base(ansi, fg, bg, cursor, selection_bg, selection_fg);
        color_edits_.clear(); // the app's edits no longer apply
        if (!same) scheme_unheard_ = true;
        ++palette_epoch_;
        touch();
    }
    // Older form: configured fg/bg, and the CURRENT slots 0-15 become the
    // configured ANSI colours (so 16 index edit_color() calls followed by
    // this one configure a whole scheme). Cursor/selection base is kept.
    // Records no ColorEdit: this is the starting state, not an app change.
    void set_default_palette_colors(Rgb fg, Rgb bg) {
        const bool same = palette_.base_fg() == fg && palette_.base_bg() == bg && [&] {
            for (std::uint8_t i = 0; i < 16; ++i)
                if (palette_.base_index(i) != palette_.by_index(i)) return false;
            return true;
        }();
        palette_.set_base_fg_bg(fg, bg);
        if (!same) scheme_unheard_ = true;
        // Those slots and fg/bg are now the base, not app edits.
        using T = ColorEdit::Target;
        std::erase_if(color_edits_, [](const ColorEdit &o) {
            return (o.target == T::index && o.index < 16) || o.target == T::fg || o.target == T::bg;
        });
        ++palette_epoch_;
    }
    // The app's colour edits since the last set_base_palette(), at most one
    // per target (the latest), in order: replaying them over the configured
    // base gives palette(). Bounded by the number of targets (~280).
    [[nodiscard]] const std::vector<ColorEdit> &color_edits() const noexcept {
        return color_edits_;
    }
    // Record a dynamic-colour change (called from OSC handling).
    void edit_color(const ColorEdit &e) {
        log_color_edit(e);
        // Keep a live palette alongside the edit log so a colour QUERY can
        // report what is actually in effect. Answering OSC 4/10/11/12 queries
        // from the built-in defaults made the terminal lie about any colour the
        // app had already set -- an app that sets a slot and reads it back saw
        // its own write vanish.
        switch (e.target) {
        case ColorEdit::Target::index:
            if (e.reset) (void)palette_.reset_index(e.index);
            else (void)palette_.set_index(e.index, e.rgb);
            break;
        case ColorEdit::Target::fg:
            if (e.reset) (void)palette_.reset_dynamic(10);
            else (void)palette_.set_default_fg(e.rgb);
            break;
        case ColorEdit::Target::bg:
            if (e.reset) (void)palette_.reset_dynamic(11);
            else (void)palette_.set_default_bg(e.rgb);
            break;
        case ColorEdit::Target::cursor:
            if (e.reset) (void)palette_.reset_dynamic(12);
            else (void)palette_.set_cursor_color(e.rgb);
            break;
        case ColorEdit::Target::dynamic: // OSC 13..19 (index = the OSC number)
            if (e.reset) (void)palette_.reset_dynamic(e.index);
            else (void)palette_.set_dynamic(e.index, e.rgb);
            break;
        case ColorEdit::Target::special: // OSC 5 slot (index 0..4)
            (void)palette_.set_special(e.index, e.reset ? std::nullopt : std::optional<Rgb>{e.rgb});
            break;
        case ColorEdit::Target::all:
            // OSC 104 with no index: the 256 palette slots only (xterm
            // ResetAnsiColorRequest), back to the configured base.
            palette_.reset_indices();
            break;
        case ColorEdit::Target::everything:
            // RIS: everything back to the CONFIGURED base (not the
            // built-ins, not whatever the program set).
            palette_.reset();
            break;
        }
        ++palette_epoch_;
        touch();
    }
    // OSC 104 with no params: reset the entire palette to defaults.
    void reset_all_palette() { edit_color({ColorEdit::Target::all, 0, true, {}}); }
    void reset_entire_palette() { edit_color({ColorEdit::Target::everything, 0, true, {}}); }
    // Whether the alternate screen is active (no scrollback while on it).
    [[nodiscard]] bool on_alt_screen() const noexcept { return on_alt_; }
    // Mouse tracking mode requested by the app (CSI ?1000/1002/1003 + ?1006).
    enum class MouseMode { off, x10, normal, button, any };
    [[nodiscard]] MouseMode mouse_mode() const noexcept { return mouse_mode_; }
    [[nodiscard]] bool mouse_sgr() const noexcept { return mouse_sgr_; }
    // What the app asked of the mouse, as encode_mouse (toe/input/mouse.hpp)
    // takes it: a host forwarding a click into this terminal spells it so.
    [[nodiscard]] MouseContext mouse_context() const noexcept {
        MouseContext c;
        switch (mouse_mode_) {
            case MouseMode::off: c.tracking = MouseTracking::off; break;
            case MouseMode::x10: c.tracking = MouseTracking::x10; break;
            case MouseMode::normal: c.tracking = MouseTracking::normal; break;
            case MouseMode::button: c.tracking = MouseTracking::button; break;
            case MouseMode::any: c.tracking = MouseTracking::any; break;
        }
        c.encoding = static_cast<MouseEncoding>(mouse_encoding_);
        return c;
    }
    // Passive mouse tracking (DECSET 2029, Contour's vt-extensions): mouse
    // events reported, but the wheel and selection stay the terminal's. A
    // capability a host turns on (`set_passive_mouse_capable`); off, the mode
    // is unknown to DECRQM and ignored, as in most terminals.
    [[nodiscard]] bool passive_mouse() const noexcept { return passive_mouse_; }
    void set_passive_mouse_capable(bool on) noexcept { passive_mouse_capable_ = on; if (!on) passive_mouse_ = false; }
    // Paste events (DECSET 5522, kitty's clipboard spec): a paste sends the
    // program the clipboard's MIME types and a one-time password instead of
    // bracketed text (toe/term/clipboard.hpp). Only for a host that answers
    // OSC 5522 (`set_clipboard_capable`); otherwise unknown to DECRQM and
    // ignored.
    [[nodiscard]] bool paste_events() const noexcept { return paste_events_; }
    [[nodiscard]] bool clipboard_capable() const noexcept { return clipboard_capable_; }
    void set_clipboard_capable(bool on) noexcept { clipboard_capable_ = on; if (!on) paste_events_ = false; }
    // Mouse pointer shape (OSC 22, kitty's spec, xterm-compatible): a stack
    // per screen (main, alternate); the top is the shape the program wants
    // over the terminal, "" when it left it to the terminal. Names are kept
    // as sent (CSS names, or xterm's X11 cursor-font aliases): the host maps.
    [[nodiscard]] const std::string& pointer_shape() const noexcept {
        static const std::string none;
        const auto& s = pointer_stack_[on_alt_ ? 1 : 0];
        return s.empty() ? none : s.back();
    }
    // One OSC 22 payload (after "22;"): set (= or bare), push (>), pop (<),
    // query (?: returns the reply payload, else ""). `known` says whether a
    // name is a shape the host can show (for queries).
    std::string pointer_osc(std::string_view payload, bool (*known)(std::string_view));
    [[nodiscard]] std::uint64_t pointer_version() const noexcept { return pointer_version_; }
    // Bracketed paste (CSI ?2004): wrap pasted text in ESC[200~ / ESC[201~.
    [[nodiscard]] bool bracketed_paste() const noexcept { return bracketed_paste_; }
    // DECCKM (CSI ?1): cursor/nav keys send SS3 (ESC O A) instead of CSI
    // (ESC [ A). vim/less/readline toggle this.
    [[nodiscard]] bool app_cursor_keys() const noexcept { return app_cursor_keys_; }
    // DECKPAM/DECKPNM (ESC =/ESC >): application keypad mode.
    [[nodiscard]] bool app_keypad() const noexcept { return app_keypad_; }

    // --- selection ---------------------------------------------------------
    // Selection granularity. Char = arbitrary span; Line = whole rows; Block =
    // rectangular column range.
    enum class SelectMode { none, character, line, block };

    // An absolute grid position: row is measured from the oldest history line
    // (history row 0), so a selection survives scrolling. Live grid row r maps
    // to absolute row history_rows() + r.
    struct AbsPos {
        std::int64_t row = 0;
        std::int32_t col = 0;
        constexpr auto operator<=>(const AbsPos &) const = default;
    };

    // Begin a selection at an absolute position (e.g. mouse-down).
    void selection_begin(AbsPos p, SelectMode mode);
    // Extend the active selection to p (e.g. mouse-drag). Honours the
    // granularity set by the last begin/word/line: a drag after a double-click
    // extends by whole WORDS and after a triple-click by whole LINES, snapping
    // both ends outward — exactly like iTerm2/kitty. A plain drag is per-cell.
    void selection_extend(AbsPos p);
    // Select the whole word under an absolute position (double-click). The span
    // follows soft-wrapped continuation rows so a wrapped word/URL selects whole.
    void selection_word(AbsPos p);
    // Select the whole line at an absolute position (triple-click). Spans the
    // full logical (soft-wrapped) line, not just the one physical row.
    void selection_line(AbsPos p);
    // Clear the selection.
    void selection_clear();
    [[nodiscard]] bool has_selection() const noexcept { return sel_mode_ != SelectMode::none; }
    [[nodiscard]] SelectMode selection_mode() const noexcept { return sel_mode_; }
    // The selection's normalized [begin, end] in absolute coordinates; {} when none.
    [[nodiscard]] std::optional<std::pair<AbsPos, AbsPos>> selection_range() const noexcept {
        if (sel_mode_ == SelectMode::none) return std::nullopt;
        return selection_span();
    }

    // Extra codepoints (beyond the built-in alnum + path/URL set) that count as
    // part of a word for double-click selection. Host wires this from config so
    // e.g. "'" or "," can be made word-joining. Empty by default.
    void set_word_separators_extra(std::u32string_view cps) { word_extra_ = cps; }

    // The combining marks attached to a cell (accents, variation selectors,
    // ZWJ emoji joins), in the order they arrived. Empty for most cells. A host
    // renders cell.cp followed by these as one cluster.
    [[nodiscard]] std::u32string_view marks_of(const Cell &c) const noexcept {
        if (c.marks == 0 || c.marks > marks_.size()) return {};
        return marks_[c.marks - 1];
    }

    // True if the cell at absolute (row,col) is within the current selection.
    [[nodiscard]] bool is_selected(std::int64_t abs_row, std::int32_t col) const noexcept;

    // Extract the selected text as UTF-8 (trailing blanks trimmed per line).
    [[nodiscard]] std::string selected_text() const;

    // --- scrollback search -------------------------------------------------
    // One match: a run of `len` cells starting at an absolute position.
    struct SearchMatch {
        AbsPos start{};
        std::int32_t len{0};
    };
    // Scan the whole ring (history + live) for `query` (UTF-8, case-insensitive
    // unless `case_sensitive`). Rebuilds the match list, keeps the current
    // index near the previous position when possible, and scrolls the current
    // match into view. Returns the number of matches (0 clears highlighting).
    std::size_t search(std::string_view query, bool case_sensitive = false);
    // Advance/retreat the current match (wraps around) and scroll it into view.
    void search_next();
    void search_prev();
    // Drop all search state (query, matches, highlighting).
    void search_clear();
    [[nodiscard]] bool searching() const noexcept { return !search_matches_.empty(); }
    [[nodiscard]] std::size_t search_count() const noexcept { return search_matches_.size(); }
    // Every match, in absolute coordinates (for a scrollbar map of the hits).
    [[nodiscard]] const std::vector<SearchMatch> &search_matches() const noexcept { return search_matches_; }
    // 1-based index of the current match (0 when none), for a "3/17" readout.
    [[nodiscard]] std::size_t search_current() const noexcept {
        return search_matches_.empty() ? 0 : search_cur_ + 1;
    }
    // Highlight predicates for the renderer (parallel to is_selected).
    [[nodiscard]] bool is_search_match(std::int64_t abs_row, std::int32_t col) const noexcept;
    [[nodiscard]] bool is_current_search_match(std::int64_t abs_row,
                                               std::int32_t col) const noexcept;

    // Total rows in the ring (history + live). An absolute row is valid in
    // [0, total_rows()). Used to clamp CommandBlock coordinates before slicing.
    [[nodiscard]] std::int64_t total_rows() const noexcept;

    // Extract UTF-8 text spanning absolute rows [row0, row1) (row1 exclusive),
    // starting at `col0` on the FIRST row (0 elsewhere). Trailing blanks are
    // trimmed per line; rows are joined with '\n'. Out-of-range rows are
    // skipped. This is how a command block's input line / output is read on
    // demand from its coordinates without the log copying the scrollback.
    [[nodiscard]] std::string text_between_abs(std::int64_t row0, std::int64_t row1,
                                               std::int32_t col0 = 0) const;

    // Convert a viewport (visible) row to an absolute row, and back.
    [[nodiscard]] std::int64_t viewport_to_abs(std::int32_t vrow) const noexcept;
    // Read-only cells of an absolute row (history row 0 = oldest), for
    // renderers that summarise the whole scrollback (a minimap). Empty span
    // when out of range.
    [[nodiscard]] std::span<const Cell> abs_row_cells(std::int64_t abs_row) const noexcept {
        if (abs_row < 0 || abs_row >= total_rows()) return {};
        const Cell *c = cell_at_abs(abs_row, 0);
        return c ? std::span<const Cell>{c, static_cast<std::size_t>(size_.cols)} : std::span<const Cell>{};
    }
    /// Does absolute row `abs_row` soft-wrap into the next (one logical line
    /// continues)? False out of range. For a host rejoining lines (copy,
    /// search) and for tests that pin reflow down.
    [[nodiscard]] bool wrapped_abs(std::int64_t abs_row) const noexcept;

    // The single reduction step: fold one parser Action into the screen. Any
    // effects the action demands (query replies, bell, …) are appended to
    // `out` — the screen performs no I/O itself; it only produces effect data.
    void apply(const vt::Action &action, Cmds &out);

    // The hot actions without the Action variant (what the parser's direct
    // path delivers): a printable-ASCII run, and a C0 control. Same effect as
    // apply(PrintRun{...}) / apply(Execute{...}).
    void apply_print_run(std::string_view ascii, Cmds &out) {
        pending_ = &out;
        put_ascii_run(ascii);
        pending_ = nullptr;
    }
    // A run of decoded non-ASCII codepoints: the same as a Print of each.
    void apply_print_text(std::span<const char32_t> text, Cmds &out) {
        pending_ = &out;
        put_text(text);
        pending_ = nullptr;
    }
    void apply_control(std::uint8_t c0, Cmds &out) {
        pending_ = &out;
        execute(c0);
        last_char_ = 0;   // REP: a control in between leaves nothing to repeat
        pending_ = nullptr;
    }
    /// A sequence the Model handled without the Screen (OSC, DEC 2034): it
    /// still comes between a character and a REP.
    void note_control() noexcept { last_char_ = 0; }

    // Convenience for tests / simple call sites: apply and return the effects.
    [[nodiscard]] Cmds apply(const vt::Action &action) {
        Cmds out;
        apply(action, out);
        return out;
    }

    // Monotonic damage counter — bumped on any mutation so the renderer can
    // skip re-uploading an unchanged grid. While synchronized output (DEC mode
    // 2026) is active the reported value is FROZEN: the app is mid-frame and
    // doesn't want the host to draw a partial update. It jumps once when the
    // app ends the batch (?2026l), so the whole frame appears atomically.
    [[nodiscard]] std::uint64_t generation() const noexcept {
        return sync_output_ ? sync_frozen_gen_ : generation_;
    }

    // True while the app is mid-frame under DEC 2026 synchronized output — i.e.
    // it has begun a batch (?2026h) and not yet committed it (?2026l). A host
    // or agent should treat the screen as NOT settled until this is false, so a
    // read/snapshot never captures a torn, half-drawn frame.
    [[nodiscard]] bool sync_active() const noexcept { return sync_output_; }

    // Where writing would happen next and how: the cursor, the pen, the
    // deferred wrap, and every mode that changes what the next byte does
    // (origin, autowrap, insert, the margins, the character sets). Everything
    // DECSC saves, and the margins it doesn't. paint_cursor_state()
    // (toe/term/paint.hpp) puts a real terminal back into it.
    struct CursorState {
        Pos pos{};
        Pen pen{};
        bool wrap_pending = false;
        bool origin = false;       // DECOM
        bool autowrap = true;      // DECAWM
        bool insert = false;       // IRM
        bool visible = true;       // DECTCEM
        std::int32_t top = 0, bottom = 0;  // the scroll region (DECSTBM), 0-based inclusive
        bool lr_margins = false;   // DECLRMM
        std::int32_t left = 0, right = 0;  // DECSLRM, 0-based inclusive
        bool g0_graphics = false, g1_graphics = false;  // DEC special graphics designated
        bool use_g1 = false;       // SO: G1 invoked into GL
        std::uint16_t link = 0;    // the OSC 8 link open for what's written next (link_uri)
    };
    [[nodiscard]] CursorState cursor_state() const noexcept {
        return {cursor_, pen_, wrap_pending_, origin_mode_, autowrap_, insert_mode_, cursor_shown_,
                scroll_top_, scroll_bottom_, lr_margins_, scroll_left_, scroll_right_,
                charset_g0_ == Charset::DecGraphics, charset_g1_ == Charset::DecGraphics, charset_use_g1_, cur_link_};
    }

    // Per-row damage token for the renderer's cache. Returns a 64-bit value
    // that changes iff viewport row `vrow`'s displayed content changed since
    // last frame — letting the renderer skip re-fingerprinting untouched rows.
    // Returns 0 ("unknown — please rehash") when scrolled into history, where
    // the fast path isn't worth the complexity. Live rows carry a per-row epoch
    // bumped by every mutation that writes them.
    //
    // A token names CONTENT, not a position: two live rows with the same
    // nonzero token hold the same cells, and a row that scrolls takes its
    // token with it. So a renderer that caches a row by its token alone
    // draws a scrolled screen from rows it already has -- a line of output
    // under a full screen rebuilds one row, not all of them.
    [[nodiscard]] std::uint64_t row_version(std::int32_t vrow) const noexcept {
        if (scroll_offset_ != 0) return 0;
        if (vrow < 0 || vrow >= size_.rows) return 0;
        // The row's own epoch OR the last screen-wide stamp, whichever is newer,
        // so stamp_all() can be O(1) (bump all_stamp_) instead of O(rows) --
        // told apart per row (bit 63: never an epoch's), so tokens stay unique.
        const std::uint64_t e = epoch_at(vrow);
        if (e > all_stamp_) return e;
        return all_stamp_ == 0 ? 0 : (1ull << 63) | (all_stamp_ << 20) | static_cast<std::uint64_t>(vrow);
    }

    // Changes whenever any scrollback row can have changed (see
    // RowRing::history_seq); distinct between the primary and alternate
    // screens. Together with row_version() for the live rows it covers every
    // cell: a cache keyed on both is never stale (tests/damage_test.cpp).
    [[nodiscard]] std::uint64_t history_epoch() const noexcept {
        return (ring_.history_seq() + (on_alt_ ? 0 : log_.seq()) * 0x100000000ull) * 2 + (on_alt_ ? 1 : 0);
    }
    /// Rows ever scrolled off the top of the primary screen into history
    /// (monotonic; never reset). Between two reads with the same history
    /// size and width, history moved by exactly this many rows -- what an
    /// overview of a FULL history (a minimap) needs to know that a new line
    /// only slid it, without re-reading every row.
    [[nodiscard]] std::uint64_t pushed_rows() const noexcept { return pushed_rows_; }
    /// Changes to history OTHER than rows pushed in at the bottom (and the
    /// oldest falling out): a resize, a clear, an edit, a screen switch.
    /// While it holds still, history only slid by pushed_rows() -- a cache
    /// over it may shift instead of rebuilding. Never misses a rewrite: any
    /// epoch change since the last push counts at once.
    [[nodiscard]] std::uint64_t history_rewrites() const noexcept {
        return rewrites_ + (history_epoch() != push_epoch_ ? 1u : 0u);
    }

private:
    // --- bounds-checked cell access (the only raw indexing in the class) ---
    [[nodiscard]] Cell &at(Row r, Col c);
    [[nodiscard]] const Cell &at(Row r, Col c) const;
    // Copy live cell (sr,sc) to (dr,dc), keeping the row's wide flag honest.
    void copy_cell(std::int32_t dr, std::int32_t dc, std::int32_t sr, std::int32_t sc);
    [[nodiscard]] std::size_t index(Row r, Col c) const noexcept;
    [[nodiscard]] Cell *cell_ptr(Row r, Col c) noexcept; // ring row pointer for bulk writes

    // Before overwriting a cell, dissolve any double-width PAIR it belongs to:
    // a wide glyph is a LEAD (width 2) + a SPACER (width 0). Overwriting either
    // half must blank the other, or an orphan lead/spacer lingers and renders as
    // a gap or a stale half-glyph. Cheap: touches at most one neighbour, only
    // when the target is actually part of a pair.
    void clean_wide_at(Row r, std::int32_t c) noexcept;
    void heal_wide(std::int32_t r, std::int32_t c0, std::int32_t c1) noexcept;
    void heal_edges(std::int32_t top, std::int32_t bottom, std::int32_t l, std::int32_t r) noexcept;

    // --- primitive operations the Actions decompose into ---
    void put(char32_t cp);
    // Fast bulk write of a printable-ASCII run at the cursor (the flood hot
    // path): fills whole spans within the current row's margin in one stamped
    // pass, wrapping via put() only at the boundary.
    void put_ascii_run(std::string_view ascii);           // write glyph at cursor, advance
    // The same for non-ASCII text: each codepoint that starts a cluster of
    // its own and fits the row goes straight into its cells; the rest (a
    // mark, a joiner, a wrap, IRM) take put().
    void put_text(std::span<const char32_t> text);
    void execute(std::uint8_t c0);   // handle a C0 control
    void csi(const vt::CsiDispatch &d);
    void csi_cold(const vt::CsiDispatch &d);
    void esc(const vt::EscDispatch &d);
    void dcs(std::string_view prefix, std::string_view data);
    void decrqss(std::string_view req);           // DECRQSS: report a setting
    [[nodiscard]] std::string current_sgr() const; // active pen as SGR params
    void report_mode(int mode, bool priv);         // DECRQM: report mode state
    // Kitty keyboard protocol CSI u variants: push/pop/set/query flags.
    void kitty_keyboard(const vt::CsiDispatch &d);
    void soft_reset(); // DECSTR: reset modes/attrs/region, keep screen content
    // DEC rectangular area ops (xterm screen.c). Rect is 0-based inclusive.
    struct Rect { int top, left, bottom, right; };
    [[nodiscard]] std::optional<Rect> parse_rect(std::span<const int> p, std::size_t at) const;
    void fill_rect(const Rect &rc, char32_t cp, bool erase);      // DECFRA / DECERA
    void selective_erase_rect(const Rect &rc);                    // DECSERA
    void copy_rect(const Rect &src, std::span<const int> p);      // DECCRA
    void mark_rect(const Rect &rc, std::span<const int> sgr, bool reverse); // DECCARA / DECRARA
    int decsace_{0};  // DECSACE: 2 = exact rectangle, else character stream

    void line_feed();
    void reverse_index();                  // RI
    void carriage_return();
    void backspace();
    void cursor_back(std::int32_t n);      // BS/CUB, with reverse wrap (?45/?1045)
    void tab();
    void reset_tab_stops();                // every 8th column (RIS, construction)
    void scroll_up(std::int32_t n);
    void scroll_down(std::int32_t n);      // SD / reverse scroll within region
    void insert_lines(std::int32_t n);     // IL
    void delete_lines(std::int32_t n);     // DL
    void insert_chars(std::int32_t n);     // ICH
    void delete_chars(std::int32_t n);     // DCH
    void insert_chars_at(std::int32_t r, std::int32_t col, std::int32_t n);
    void delete_chars_at(std::int32_t r, std::int32_t col, std::int32_t n);
    // xterm xtermColScroll: DECIC/DECDC (at the cursor) and DECBI/DECFI (at
    // the left margin) shift the margin box's columns on every region row.
    void column_scroll(std::int32_t n, bool to_left, std::int32_t at_col);
    void column_scroll(std::int32_t n, bool to_left);
    [[nodiscard]] bool col_in_margins(std::int32_t c) const noexcept;
    void erase_chars(std::int32_t n);      // ECH
    void cursor_tab(std::int32_t n);       // CHT (forward tab stops)
    void cursor_back_tab(std::int32_t n);  // CBT (backward tab stops)
    void set_tab_stop();                   // HTS (set tab at cursor col)
    void clear_tab_stop(int mode);         // TBC (0 = at cursor, 3 = all)
    [[nodiscard]] std::int32_t next_tab_stop(std::int32_t col) const noexcept;
    [[nodiscard]] std::int32_t prev_tab_stop(std::int32_t col) const noexcept;
    void set_scroll_region(int top, int bottom); // DECSTBM
    void set_lr_margins(int left, int right);     // DECSLRM
    void reset_line_attrs();                      // every row single width (xterm_ResetDouble)
    // The active right/left column bound: the margin when DECLRMM is on AND
    // the cursor is inside the margins, else the screen edge.
    //
    // That condition matters: per DEC STD 070 the margins bound the cursor
    // only while it is within them. A cursor placed to the LEFT of the left
    // margin (or right of the right margin) — which CUP can do, since it
    // addresses the whole page unless DECOM is on — wraps at the screen edge,
    // not at the margin. Clamping unconditionally meant text written outside
    // the margins was truncated and the columns beyond the right margin could
    // never be reached at all.
    // xterm dotext/WriteText: a glyph wraps at the right margin unless the
    // cursor is already past it (then the screen edge), and a wrap lands on
    // the left margin. With DECLRMM off the margins are the screen edges.
    [[nodiscard]] std::int32_t left_bound() const noexcept {
        return lr_margins_ ? scroll_left_ : 0;
    }
    [[nodiscard]] std::int32_t right_bound() const noexcept {
        const std::int32_t r = (lr_margins_ && cursor_.col.get() <= scroll_right_) ? scroll_right_ : size_.cols - 1;
        if (!ring_.any_attr()) [[likely]] return r;   // no double-size line anywhere
        return std::min(r, line_last_col(cursor_.row.get()));
    }
    // The last column text reaches on grid row `row`: half the line on a
    // double-width or double-height one (xterm LineMaxCol: max_col / 2).
    [[nodiscard]] std::int32_t line_last_col(std::int32_t row) const noexcept {
        if (!ring_.any_attr() || row < 0 || row >= size_.rows || ring_.view_attr(row) == 0) return size_.cols - 1;
        return (size_.cols - 1) / 2;
    }
    // Is the cursor's column inside the left/right margins? False whenever
    // DECLRMM is off, in which case the margins don't exist.
    [[nodiscard]] bool cursor_within_margins() const noexcept {
        if (!lr_margins_) return false;
        const std::int32_t c = cursor_.col.get();
        return c >= scroll_left_ && c <= scroll_right_;
    }
    // The margins as such, ignoring where the cursor is. Operations that act on
    // a REGION rather than relative to the cursor (IL/DL, scrolling) use these.
    [[nodiscard]] std::int32_t margin_left() const noexcept {
        return lr_margins_ ? scroll_left_ : 0;
    }
    [[nodiscard]] std::int32_t margin_right() const noexcept {
        return lr_margins_ ? scroll_right_ : size_.cols - 1;
    }
    // xterm's ScrnLeftMargin/ScrnRightMargin (the same thing, by xterm's name).
    [[nodiscard]] std::int32_t margin_left_abs() const noexcept { return margin_left(); }
    [[nodiscard]] std::int32_t margin_right_abs() const noexcept { return margin_right(); }
    // xterm CursorSet: 0-based (row, col), relative to the margins in DECOM.
    void cursor_set(std::int32_t row, std::int32_t col);
    // xterm CursorRow/CursorCol: the cursor in cursor_set's coordinates.
    [[nodiscard]] std::int32_t cursor_row_rel() const noexcept;
    [[nodiscard]] std::int32_t cursor_col_rel() const noexcept;
    // True if the cursor is within the vertical scroll region (margins only
    // constrain operations when the cursor is inside the region).
    [[nodiscard]] bool cursor_in_region() const noexcept {
        const std::int32_t r = cursor_.row.get(), c = cursor_.col.get();
        return r >= scroll_top_ && r <= scroll_bottom_ && c >= left_bound() && c <= right_bound();
    }
    void save_cursor();                    // DECSC / CSI s
    void restore_cursor();                 // DECRC / CSI u
    void set_private_mode(int mode, bool set); // CSI ? Pm h/l
    void enter_alt_screen();
    void leave_alt_screen();
    void erase_in_display(int mode, bool selective = false);  // ED / DECSED
    void erase_in_line(int mode, bool selective = false);     // EL / DECSEL
    void move_cursor_abs(Row r, Col c);
    // CUU/CUD/CNL/CPL: move by `delta` rows, stopping at the scroll region's
    // edge if the cursor started inside it. `to_first_col` also returns to the
    // left margin (CNL/CPL).
    void move_cursor_vert(std::int32_t delta, bool to_first_col);
    // CUF/CUB: move by `delta` columns, bounded by the left/right margins when
    // the cursor is within them.
    void move_cursor_horiz(std::int32_t delta);
    // Like move_cursor_abs, but interprets (r,c) per DECOM: when origin mode is
    // on they are relative to the scroll region / left margin, and the cursor
    // is confined to it. Used by CUP, HVP and VPA.
    void move_cursor_origin(Row r, Col c);
    void apply_sgr(std::span<const int> params, std::span<const std::uint8_t> sub);
    void clamp_cursor() noexcept;
    void touch() noexcept { ++generation_; }

    // Background Color Erase (BCE). Every erase/clear op (ECH, EL, ED, DCH,
    // ICH gap, scroll-blank) fills with THIS, not a default cell: xterm-family
    // terminals fill erased cells with the CURRENT background colour, which is
    // how full-screen TUIs (htop meter bars, powerline fills, colour panes)
    // paint solid coloured regions with a single erase. We keep the pen's bg
    // and the reverse flag (a reversed blank shows the fg colour) but drop the
    // fg colour and text-decoration attrs, which don't affect a space.
    [[nodiscard]] Cell blank_cell() const noexcept {
        Pen p;
        p.bg = pen_.bg;
        p.attr = pen_.attr & Attr::Reverse;
        return Cell{U' ', p, 1};
    }

    // --- per-row damage epochs (renderer cache fast-path) ------------------
    // Each live grid row carries a 64-bit epoch drawn from a monotonic global
    // sequence; a write to the row stamps it with a fresh value. The renderer
    // reads row_version() to skip re-fingerprinting rows that didn't change.
    // Stored as a ring (row r at (epoch_base_ + r) % rows), so a full-screen
    // scroll moves every row's epoch with it in O(1), like the rows' own ring.
    std::vector<std::uint64_t> row_epoch_{};
    std::size_t epoch_base_{0};
    std::uint64_t epoch_seq_{1};
    std::uint64_t all_stamp_{0}; // last screen-wide stamp (O(1) stamp_all)
    bool all_pending_{false};    // rows may still be under all_stamp_: made their own before they move
    [[nodiscard]] std::uint64_t& epoch_at(std::int32_t r) noexcept {
        std::size_t i = epoch_base_ + static_cast<std::size_t>(r);
        if (i >= row_epoch_.size()) i -= row_epoch_.size();
        return row_epoch_[i];
    }
    [[nodiscard]] std::uint64_t epoch_at(std::int32_t r) const noexcept {
        std::size_t i = epoch_base_ + static_cast<std::size_t>(r);
        if (i >= row_epoch_.size()) i -= row_epoch_.size();
        return row_epoch_[i];
    }
    void reset_epochs() {
        row_epoch_.assign(static_cast<std::size_t>(std::max(size_.rows, 0)), 0);
        epoch_base_ = 0;
    }
    void stamp(std::int32_t live_row) noexcept {
        if (live_row >= 0 && live_row < static_cast<std::int32_t>(row_epoch_.size()))
            epoch_at(live_row) = ++epoch_seq_;
    }
    // Stamp a contiguous range of rows [lo, hi] (inclusive), each with its own
    // fresh epoch (tokens name content: two rows never share one). Used by
    // insert-delete-lines and margin scrolls so only the rows that actually
    // moved are re-fingerprinted -- vs stamp_all(), the whole grid.
    void stamp_range(std::int32_t lo, std::int32_t hi) noexcept {
        const std::int32_t n = static_cast<std::int32_t>(row_epoch_.size());
        if (lo < 0) lo = 0;
        if (hi >= n) hi = n - 1;
        for (std::int32_t r = lo; r <= hi; ++r)
            epoch_at(r) = ++epoch_seq_;
    }
    // Rows [lo, hi] scrolled by n (n > 0: up, toward lo; n < 0: down): each
    // row's epoch travels with it, and only the |n| rows that open are new.
    // Rows still under a screen-wide stamp get epochs of their own first
    // (their tokens named positions; they are about to move) -- once per
    // stamp_all, so a flood's every line costs O(n), not O(rows).
    void slide_stamps(std::int32_t lo, std::int32_t hi, std::int32_t n) noexcept {
        const std::int32_t rows = static_cast<std::int32_t>(row_epoch_.size());
        if (lo < 0) lo = 0;
        if (hi >= rows) hi = rows - 1;
        if (hi < lo || n == 0) return;
        const std::int32_t span = hi - lo + 1, k = n > 0 ? n : -n;
        if (all_pending_) {
            for (std::int32_t r = 0; r < rows; ++r)
                if (auto& e = epoch_at(r); e <= all_stamp_) e = ++epoch_seq_;
            all_pending_ = false;
        }
        if (k >= span) {
            stamp_range(lo, hi);
            return;
        }
        if (lo == 0 && hi == rows - 1) {   // the whole screen: the ring turns
            const auto sz = static_cast<std::size_t>(rows);
            epoch_base_ = n > 0 ? (epoch_base_ + static_cast<std::size_t>(k)) % sz : (epoch_base_ + sz - static_cast<std::size_t>(k)) % sz;
        } else if (n > 0) {
            for (std::int32_t r = lo; r + k <= hi; ++r) epoch_at(r) = epoch_at(r + k);
        } else {
            for (std::int32_t r = hi; r - k >= lo; --r) epoch_at(r) = epoch_at(r - k);
        }
        if (n > 0) stamp_range(hi - k + 1, hi);
        else stamp_range(lo, lo + k - 1);
    }
    void stamp_all() noexcept {
        // O(1): bump the screen-wide stamp; row_version() folds it in per read.
        all_stamp_ = ++epoch_seq_;
        all_pending_ = true;
    }

    Extent size_{};
    // Unified zero-copy row ring: the live grid AND scrollback share one arena
    // (see toe/term/rowring.hpp). A full-screen scroll is O(1) index work — no
    // row copy — because the scrolled-off row is already in the ring.
    RowRing ring_{};
    // The INACTIVE screen buffer, swapped in/out on alt-screen enter/leave. We
    // std::swap(ring_, alt_ring_) instead of copying the whole grid in and out
    // — O(1) vector swaps vs a per-cell memcpy of the entire screen on every
    // toggle (vim/less/htop each do it, and a torture toggle-storm did it 100k+
    // times). The primary's scrollback rides along in the swapped-out ring,
    // preserved intact.
    RowRing alt_ring_{};
    bool alt_used_{false}; // alt_ring_ holds a live alternate screen (kept between switches)
    mutable std::vector<Cell> scratch_row_{}; // scratch for padded reads if needed
    Pos cursor_{};
    Pen pen_{};
    bool wrap_pending_{false};   // DEC-style deferred wrap at right margin
    std::uint64_t generation_{1};
    bool origin_mode_{false};          // DECOM: coords relative to the region?
    bool sync_output_{false};          // DEC 2026 synchronized-output active?
    std::uint64_t sync_frozen_gen_{1}; // generation reported while sync is on
    bool focus_events_{false};         // DEC 1004 focus reporting requested?

    // Transient effect accumulator: valid only for the duration of an apply()
    // call, so query handlers (csi/esc/dcs) can emit Cmds without an I/O sink.
    Cmds *pending_{nullptr};
    void reply(std::string bytes) const {
        if (pending_) pending_->emplace_back(WriteChild{std::move(bytes)});
    }

    // Scroll region (DECSTBM), 0-based inclusive. Defaults to the whole grid.
    std::int32_t scroll_top_{0};
    std::int32_t scroll_bottom_{0}; // set to rows-1 in ctor/resize
    // Left/right margins (DECSLRM), 0-based inclusive. Only active when the
    // DECLRMM mode (?69) is enabled; otherwise the full width [0, cols-1].
    std::int32_t scroll_left_{0};
    std::int32_t scroll_right_{0};  // set to cols-1 in ctor/resize
    bool lr_margins_{false};        // DECLRMM (?69): left/right margins active

    // Saved cursor state (DECSC/DECRC, CSI s/u). One per buffer, like xterm:
    // the primary and the alternate screen each keep their own. Everything
    // the VT420 manual says DECSC saves, plus the pending-wrap flag.
    struct SavedCursor {
        bool saved = false;
        Pos pos{};
        Pen pen{};
        bool origin = false;
        bool autowrap = true;
        bool wrap_pending = false;
        bool protect = false;
        std::uint8_t g0 = 0, g1 = 0;  // Charset values
        bool use_g1 = false;
    };
    SavedCursor saved_[2]{};  // [0] primary, [1] alternate

    // Character protection. DEC (DECSCA) protects against the SELECTIVE erases
    // (DECSED/DECSEL/DECSERA) only; ISO (SPA/EPA) protects against the plain
    // erases (ED/EL/ECH/DECERA...) too. A cell's protection rides in its pen.
    enum class Protect : std::uint8_t { off, dec, iso };
    Protect protect_kind_{Protect::off};  // which kind was last selected (xterm: one at a time)
    bool any_protected_{false};           // a protected glyph was ever written (fast-path gate)
    void set_protect(Protect kind, bool on) noexcept {
        protect_kind_ = kind;
        pen_.attr &= ~(Attr::DecProtect | Attr::IsoProtect);
        if (on) {
            pen_.attr |= kind == Protect::iso ? Attr::IsoProtect : Attr::DecProtect;
            any_protected_ = true;
        }
    }
    // Erase primitives that honour protection (see erase_guard).
    void erase_span(std::int32_t r, std::int32_t c0, std::int32_t c1, Attr guard);
    [[nodiscard]] Attr erase_guard(bool selective) const noexcept;

    // More modes.
    bool insert_mode_{false};       // IRM (CSI 4 h): glyphs insert, shifting right
    bool newline_mode_{false};      // LNM (CSI 20 h): LF/VT/FF also return
    bool reverse_wrap_{false};      // ?45: BS/CUB wrap back along a soft-wrapped line
    bool reverse_wrap_ext_{false};  // ?1045: BS/CUB wrap to any previous line
    bool allow_deccolm_{false};     // ?40: DECCOLM honoured
    bool deccolm_{false};           // ?3: 132-column mode (reported; host resizes)
    bool decsclm_{false};           // ?4: smooth scroll (reported only)
    bool decscnm_{false};           // ?5: reverse video screen
    bool decbkm_{false};            // ?67: backarrow sends BS
    bool titeinhibit_{false};       // xterm titeInhibit: 47/1047/1049 don't switch
    bool decncsm_{false};           // ?95: DECCOLM doesn't clear
    bool curses_more_{false};       // ?41: xterm curses hack
    int checksum_ext_{0};           // XTCHECKSUM (CSI Ps # y): DECRQCRA variant bits
    bool cursor_blink_esc_{false};  // ?12
    bool kam_{false};               // KAM
    bool srm_{false};               // SRM
    std::set<int> inert_modes_{};   // settable DEC modes with no effect on the model
    int mouse_encoding_{0};         // 0 X10 bytes, 1005 UTF-8, 1006 SGR, 1015 urxvt, 1016 SGR-pixels
    void set_ansi_mode(int mode, bool set);
    void xtsave(int mode);
    void xtrestore(int mode);
    void set_title_mode(int m, bool on);
    void window_op(std::span<const int> p, std::uint32_t omitted);
    [[nodiscard]] std::string report_sgr(const Rect &rc) const;
    bool title_utf8_{false};        // title modes (CSI > Ps t / T)
    bool title_hex_{false};         // query titles in hex
    bool title_set_hex_{false};     // OSC titles arrive in hex
    [[nodiscard]] std::string title_for_report(const std::string &t) const;
public:
    [[nodiscard]] std::string title_from_osc(std::string_view t) const;
private:
    int decscl_level_{5};           // DECSCL conformance level (VT520 = 5)
    bool alt_scroll_{false};        // ?1007 alternate scroll
    bool meta_sends_esc_{false};    // ?1036
    bool color_scheme_report_{false};  // ?2031: report light/dark changes
    bool known_dark_{true};            // the side the app last heard (2031 set, 996, a notice)
    bool scheme_unheard_{false};       // the configured scheme changed since the last notice
    static double luma(Rgb c) noexcept { // WCAG relative luminance
        const auto lin = [](std::uint8_t v) {
            const double s = v / 255.0;
            return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b);
    }
    bool in_band_resize_{false};    // ?2048: report resizes in-band
    bool passive_mouse_{false};     // ?2029: passive mouse tracking
    bool passive_mouse_capable_{false};
    bool paste_events_{false};      // ?5522: paste events (MIME types + a password)
    bool clipboard_capable_{false};
    std::vector<std::string> pointer_stack_[2]{};   // OSC 22: main, alternate
    std::uint64_t pointer_version_{0};
    // Window/icon title stacks (CSI 22/23 t).
    struct TitleEntry {
        std::optional<std::string> window, icon;
    };
    std::vector<TitleEntry> title_stack_{};
    std::string icon_title_{};
    std::string window_title_{};
    // Window state as the program last requested it (XTWINOPS), reported
    // back coherently; the host performs the real thing (WindowOp/ResizePty).
    bool iconified_{false};
    bool maximized_{false};
    Extent restore_size_{};
    std::int32_t window_x_{0}, window_y_{0};
    Extent display_{}; // the display, in cells (host-provided; 0 = the screen size)
    std::optional<Extent> resize_request_{};
    void request_resize(Extent e) noexcept { resize_request_ = e; }

public:
    /// The display the window lives on, in cells: what "maximize" and a
    /// zero-size resize request grow to, and what CSI 19 t reports.
    void set_display_size(Extent e) noexcept { display_ = e; }
    /// A size the program asked for (XTWINOPS/DECCOLM/DECSLPP/DECSNLS), not
    /// yet applied. The reducer applies it between actions, as a terminal
    /// resizes before reading on; hosts never need to call this.
    [[nodiscard]] std::optional<Extent> take_resize_request() noexcept { return std::exchange(resize_request_, std::nullopt); }
    // Window / icon titles (OSC 0/1/2), kept here so XTWINOPS can report and
    // stack them. Model::title mirrors window_title().
    void set_window_title(std::string t);
    void set_icon_title(std::string t) { icon_title_ = std::move(t); }
    [[nodiscard]] const std::string &window_title() const noexcept { return window_title_; }
    [[nodiscard]] const std::string &icon_title() const noexcept { return icon_title_; }
    [[nodiscard]] bool insert_mode() const noexcept { return insert_mode_; }
    [[nodiscard]] bool newline_mode() const noexcept { return newline_mode_; }
    // DECSCNM (CSI ? 5 h/l): the app asked for the whole screen in reverse
    // video. toe only tracks it; the host swaps default fg/bg when drawing.
    [[nodiscard]] bool reverse_video() const noexcept { return decscnm_; }
    [[nodiscard]] int mouse_encoding() const noexcept { return mouse_encoding_; }
    [[nodiscard]] bool alternate_scroll() const noexcept { return alt_scroll_; }
    [[nodiscard]] bool backarrow_sends_bs() const noexcept { return decbkm_; }
    [[nodiscard]] bool keyboard_locked() const noexcept { return kam_; }
    [[nodiscard]] bool color_scheme_reports() const noexcept { return color_scheme_report_; }
    // Light or dark (CSI ? 996 n, DSR 997): the configured paper against the
    // configured text, so a mid-grey paper under dark text is light. The
    // app's own OSC 11 does not count: it asks what the user's scheme is.
    [[nodiscard]] bool dark_scheme() const noexcept {
        return luma(palette_.base_bg()) <= luma(palette_.base_fg());
    }
    // Mode 2031 (colour-palette update notifications, contour/kitty/ghostty):
    // once the configured scheme (set_base_palette) changed since the app
    // last heard, the DSR 997 it asked for (CSI ? 997 ; 1 n dark, 2 light);
    // empty when none is owed. Any change counts, not only a light/dark flip
    // (contour's spec: "also if the user explicitly changed color scheme"),
    // since programs re-read the colours on it (OSC 10/11/4). The same scheme
    // set again is no news. Taking it marks it heard. A palette set outside
    // apply() has no reply sink, so the embedder writes this to the child.
    [[nodiscard]] std::string take_color_scheme_report() {
        if (!color_scheme_report_) { scheme_unheard_ = false; return {}; }
        if (!scheme_unheard_ && dark_scheme() == known_dark_) return {};
        scheme_unheard_ = false;
        known_dark_ = dark_scheme();
        return known_dark_ ? "\x1b[?997;1n" : "\x1b[?997;2n";
    }
    [[nodiscard]] bool in_band_resize() const noexcept { return in_band_resize_; }

private:
    // XTSAVE / XTRESTORE (CSI ? Pm s / r): saved DEC private mode values.
    std::vector<std::pair<int, bool>> saved_modes_{};
    // SGR stack (XTPUSHSGR / XTPOPSGR, CSI # { / # }).
    std::vector<Pen> sgr_stack_{};

    // Terminal modes (DEC private).
    bool cursor_shown_{true};
    CursorStyle cursor_style_{};
    char32_t last_char_{0}; // last printed codepoint, for REP (CSI b)
    std::string preedit_{};       // IME composition string (empty = none)
    int preedit_cursor_{-1};      // caret position within preedit, in cells
    // (DEC line attributes, ESC # 3/4/5/6, are per row in the ring: they
    // move with their row and belong to its buffer. See RowRing::attr_abs.)
    // Kitty keyboard flag stack; back() is active. Never empty (base = 0).
    // The kitty keyboard flags: a stack per screen (main, alternate), as the
    // protocol requires -- an editor's flags on the alternate screen never
    // leak into the shell's on the main one.
    std::vector<std::uint8_t> kitty_stack_[2]{{0}, {0}};
    int modify_other_keys_ = 0;
    // Dynamic-colour edits (OSC 4/104/10/11/12/112), applied by the renderer.
    // Bounded: an edit replaces the previous one to the same target, a full
    // index reset drops the index edits it covers, RIS drops everything.
    std::vector<ColorEdit> color_edits_{};
    void log_color_edit(const ColorEdit &e) {
        using T = ColorEdit::Target;
        if (e.target == T::everything) {
            color_edits_.clear();
        } else {
            std::erase_if(color_edits_, [&](const ColorEdit &o) {
                if (e.target == T::all) return o.target == T::all || o.target == T::index;
                return o.target == e.target && o.index == e.index;
            });
        }
        color_edits_.push_back(e);
    }
    std::uint64_t palette_epoch_{0};
    Palette palette_{}; // the live palette: the configured base with color_edits_ applied
    bool on_alt_{false};
    bool bracketed_paste_{false};
    bool app_cursor_keys_{false};
    bool app_keypad_{false};
    bool autowrap_{true}; // DECAWM (?7): wrap at right margin (on by default)
    bool mouse_sgr_{false};
    MouseMode mouse_mode_{MouseMode::off};

    // Saved primary cursor position while the alternate screen is active (the
    // grid itself lives in the swapped-out alt_ring_, above).
    Pos saved_primary_cursor_{};

    // OSC 8 hyperlinks. cur_link_ is the id stamped onto glyphs written while a
    // link is open; 0 = none. links_ interns the URIs (links_[id-1]); an id
    // never repeats a URI within a run so hovering/clicking a whole link works.
    std::uint16_t cur_link_{0};
    std::string cur_link_key_{};              // the OSC 8 id= param, for coalescing
    std::vector<std::string> links_{};        // id-1 -> URI
    std::uint16_t hover_link_{0};             // link id under the pointer, 0=none

    // Combining marks attached to cells (Cell::marks is a 1-based index here).
    // Interned: identical sequences share a slot, so a screenful of the same
    // accented letter costs one entry. Up to 16383 distinct sequences (the
    // index is 14 bits); past that, further marks are dropped rather than
    // corrupting the base glyph.
    std::vector<std::u32string> marks_{};
    std::unordered_map<std::u32string, std::uint16_t> marks_at_{};   // sequence -> index
    static constexpr std::size_t kMaxMarks = (1u << 14) - 1;
    static constexpr std::size_t kMaxClusterLen = 32;   // a family, a tagged flag, a conjunct stack
    // Mode 2027: cells are grapheme clusters (UAX #29), as wide as the
    // cluster's first character asks (VS16/VS15 aside). Off: every
    // codepoint with a width takes its own cells, as wcwidth() counts them.
    bool grapheme_clusters_{true};
    // The last cluster written ends in a Prepend character (UAX #29 GB9b:
    // an Arabic number sign, an end-of-ayah mark): whatever is printed next
    // joins it, so the next put() goes the general way, past the fast paths
    // that know no cluster can take a plain letter. Conservative: put()
    // clears it and join_cluster decides from the cell itself.
    bool prepend_pending_{false};

    // Intern a mark sequence, returning its 1-based index (0 if the table is
    // full).
    std::uint16_t intern_marks(const std::u32string &seq);
    // Append a combining mark to the cell left of the cursor (the last glyph
    // written). No-op at the start of a line with nothing before it.
    void attach_mark(char32_t cp);
    // Mode 2027: `cp` continues the cluster left of the cursor -- join it,
    // and widen or narrow the cell if the cluster now asks to be (VS16,
    // VS15). False when `cp` starts a cluster of its own.
    bool join_cluster(char32_t cp);
    // A picture was just displayed (kitty a=T / a=p, sixel): move the cursor
    // past it, as the protocol says.
    void cursor_past_picture();
    [[nodiscard]] GfxContext gfx_context() const noexcept;
    // Text scrolled `amount` rows (< 0 up) in [top, bottom]: the pictures follow.
    void scroll_pictures(std::int32_t amount, std::int32_t top, std::int32_t bottom);
    // After a reflow, given the history's size before it.
    void reflow_pictures(std::int64_t hist0);
    void xtsmgraphics(std::span<const int> p);

    // Inline pictures, one set per screen (swapped with the buffers).
    // Placements live in rows relative to the first live row.
    Graphics graphics_{};
    Graphics alt_graphics_{};
    bool decsdm_{false};        // mode 80: sixel display mode (no scrolling, at the origin)
    int cell_w_{0}, cell_h_{0}; // host-provided, for sizing image placements

    // Tab stops: one flag per column (default every 8th).
    std::vector<bool> tab_stops_{};

public:
    // OSC 8 hyperlink open/close (called by the OSC handler). params = the id=
    // section, uri = target; an empty uri closes the current link.
    void set_hyperlink(std::string_view params, std::string_view uri);

    // The OSC 8 URI under a viewport cell, or empty if none. The host opens it
    // on click.
    [[nodiscard]] std::string_view link_at(std::int32_t vrow, std::int32_t col) const noexcept;
    // The URI behind an OSC 8 link id (Cell::link), wherever the cell is --
    // history included; empty for 0 or an id the table no longer holds.
    [[nodiscard]] std::string_view link_uri(std::uint16_t id) const noexcept {
        return id != 0 && id - 1u < links_.size() ? std::string_view(links_[id - 1u]) : std::string_view{};
    }

    // Highlight (hover-underline) the link under a viewport cell so it reads as
    // clickable. Pass (-1,-1) to clear. Returns true if the hovered link id
    // changed (the host uses that to trigger a redraw).
    bool set_hover(std::int32_t vrow, std::int32_t col) noexcept;

    // A plain-text URL (http(s)://, file://, www.) under a viewport cell,
    // for click-to-open when there is no OSC 8 link; empty if none. The view
    // is valid until the next call.
    [[nodiscard]] std::string_view url_at(std::int32_t vrow, std::int32_t col) const noexcept {
        return detect_url_at(vrow, col);
    }
    [[nodiscard]] std::uint16_t hover_link() const noexcept { return hover_link_; }

    // Focus reporting (DEC 1004): when the app enabled it, returns the bytes to
    // send the child on focus in/out (CSI I / CSI O), else empty. The host
    // writes them to the PTY.
    [[nodiscard]] std::string_view report_focus(bool focused) const noexcept {
        if (!focus_events_) return {};
        return focused ? "\x1b[I" : "\x1b[O";
    }
    // Whether the app asked for focus reports (DEC 1004).
    [[nodiscard]] bool focus_reporting() const noexcept { return focus_events_; }

    // Inline pictures (kitty graphics, sixel, iTerm2). The renderer asks
    // picture_draws() where each lands and reads the pixels from graphics().
    [[nodiscard]] const Graphics &graphics() const noexcept { return graphics_; }
    // A host moving this terminal (restore.hpp): see Graphics::adopt.
    bool adopt_picture(std::uint32_t id, bool anonymous, std::uint32_t number, bool transient, std::vector<Placement> placements) {
        const bool ok = graphics_.adopt(id, anonymous, number, transient, std::move(placements));
        if (ok) touch();
        return ok;
    }
    // Every picture in view this frame -- placements and Unicode
    // placeholder cells -- in draw order (z, then image id).
    [[nodiscard]] std::vector<PictureDraw> picture_draws() const;
    // The colours palette-indexed (f=8/16) pictures are painted in (see
    // Graphics::set_colors). True if any repainted.
    bool set_picture_colors(const std::array<Rgb, 256> &colors);
    // OSC 1337 ; <this>: an iTerm2 inline image (File=, MultipartFile=,
    // FilePart=, FileEnd). True if a picture was placed.
    bool inline_image(std::string_view osc);
    // Cell metrics the graphics layer needs to size placements; set by the host.
    void set_cell_size(int w, int h) noexcept { cell_w_ = w; cell_h_ = h; }
    // How many bytes of pixels each screen (primary, alternate) keeps for
    // pictures before the oldest unplaced ones go (default: kitty's 320 MB).
    void set_graphics_quota(std::size_t bytes) noexcept {
        graphics_.set_quota(bytes);
        alt_graphics_.set_quota(bytes);
    }
    // Advance image animations to now_ms; bumps damage on a frame change.
    bool tick_animations(std::uint64_t now_ms) {
        if (graphics_.advance_animations(now_ms)) { touch(); return true; }
        return false;
    }
    [[nodiscard]] std::uint64_t next_animation_deadline() const noexcept {
        return graphics_.next_animation_deadline();
    }

private:
    // Character-set state (VT100 line-drawing). G0/G1 each hold ASCII or the
    // DEC Special Graphics set; SI (^O) selects G0, SO (^N) selects G1. When
    // the active set is DecGraphics, ASCII 0x5F..0x7E are mapped to the box-
    // drawing / block Unicode glyphs — this is how tmux, dialog, mc and older
    // ncurses apps draw borders without UTF-8.
    enum class Charset : std::uint8_t { Ascii, DecGraphics };
    Charset charset_g0_{Charset::Ascii};
    Charset charset_g1_{Charset::Ascii};
    bool charset_use_g1_{false}; // SO active?
    [[nodiscard]] char32_t map_charset(char32_t cp) const noexcept;

    // Selection state, in absolute (history-aware) coordinates.
    SelectMode sel_mode_{SelectMode::none};
    AbsPos sel_anchor_{};
    AbsPos sel_active_{};

    // Drag granularity: after a double/triple click the drag snaps to whole
    // words / lines. `sel_pivot_lo_`/`sel_pivot_hi_` hold the ORIGINAL clicked
    // word (or line) span so extension pins the far edge to it as the pointer
    // sweeps past the anchor in either direction.
    enum class Grain { cell, word, line };
    Grain sel_grain_{Grain::cell};
    AbsPos sel_pivot_lo_{};
    AbsPos sel_pivot_hi_{};

    // Extra word-joining codepoints from config (see set_word_separators_extra).
    std::u32string word_extra_{};

    // Scrollback search state. Matches are in absolute coords, sorted by row
    // then col. search_cur_ indexes the "current" (strongly highlighted) match.
    std::vector<SearchMatch> search_matches_{};
    std::size_t search_cur_{0};
    std::u32string search_query_{}; // decoded query, retained for re-scan on new output
    bool search_case_{false};

    // Normalized [begin, end] of the current selection (begin <= end).
    [[nodiscard]] std::pair<AbsPos, AbsPos> selection_span() const noexcept;

    // Compute the soft-wrap-aware word span containing p. Returns {p,p} when p
    // is not on a word codepoint. Shared by double-click and word-drag.
    [[nodiscard]] std::pair<AbsPos, AbsPos> word_bounds_at(AbsPos p) const noexcept;
    // The full logical (soft-wrap-joined) line span containing absolute row.
    [[nodiscard]] std::pair<AbsPos, AbsPos> line_bounds_at(std::int64_t abs_row) const noexcept;
    // Auto-detect a bare URL (http/https/ftp/file/mailto) under a viewport
    // cell, for click-to-open when there's no OSC 8 link. Result cached in
    // detected_url_ (the returned view is valid until the next link_at call).
    [[nodiscard]] std::string_view detect_url_at(std::int32_t vrow,
                                                 std::int32_t col) const noexcept;
    mutable std::string detected_url_{};
    // Fetch the cell at an absolute row/col (history or live), or nullptr.
    [[nodiscard]] const Cell *cell_at_abs(std::int64_t abs_row, std::int32_t col) const noexcept;
    // History is TWO parts, oldest first: the log of logical lines (what
    // scrolled off before the last resize, held width-free: a resize never
    // touches it) and the ring's own scrollback (rows pushed since, at the
    // current width). Absolute rows run across both, then the live grid.
    friend struct PackAccess;  // (pack.cpp: unpacking writes the log and the grid directly)
    LineLog log_{};
    [[nodiscard]] std::size_t log_rows() const noexcept { return on_alt_ ? 0 : static_cast<std::size_t>(log_.rows()); }
    [[nodiscard]] std::size_t hist_rows() const noexcept { return log_rows() + ring_.scrollback(); }
    // One history row painted from the log, for pointer-returning reads.
    // Slot = row mod (2 x rows): any screenful of consecutive rows (and its
    // neighbours) is resident at once, so spans a renderer holds stay valid.
    // Keyed by the log's stable row number (row_base() + abs) and edit_seq():
    // a flood pushing and evicting history leaves a painted row good.
    struct LogRowCache { std::uint64_t row = ~std::uint64_t{0}; std::uint64_t seq = 0; std::int32_t cols = 0; bool soft = false; std::vector<Cell> cells; };
    mutable std::vector<LogRowCache> log_cache_{};
    [[nodiscard]] const LogRowCache &log_row(std::int64_t abs) const noexcept;

    // (scrollback, soft-wrap flags and DEC line attributes live in ring_)
    std::int32_t scroll_offset_{0};                 // rows scrolled into history
    std::size_t max_history_{10000};                // ring-buffer cap
    std::uint64_t pushed_rows_{0};                  // see pushed_rows()
    std::uint64_t rewrites_{0};                     // see history_rewrites()
    std::uint64_t push_epoch_{~std::uint64_t{0}};   // history_epoch() right after the last push
    std::vector<ScrollMark> scroll_marks_{};        // command minimap segments
    std::int64_t rail_hover_row_{-1};               // rail hover row (-1 = none)
    std::int64_t focused_start_{-1}, focused_end_{-1}; // jumped-to block span

    // Rewrap all content (history + live) from old_cols to the new width when a
    // resize changes the column count. Preserves logical lines + the cursor.
    void reflow(Extent old_size, Extent new_size, std::int64_t keep_from = -1, bool to_end = false);
    std::vector<std::int64_t> reflow_map_{};   // old abs row -> new abs row, from the last resize
    std::int64_t resize_keep_from_ = -1;

    // Reusable scratch for reflow, so a drag-resize / font-zoom storm reuses one
    // allocation instead of churning ~2 heap allocs per row every frame. The
    // whole buffer is represented FLAT: `reflow_cells_` is a single cell arena,
    // and `reflow_lines_`/`reflow_rows_` index into it as (offset,len) spans —
    // no per-line/per-row std::vector, so a resize is O(cells) copies with O(1)
    // allocations (amortised) rather than O(rows) heap traffic.
    struct Span {
        std::uint32_t off;   // logical lines: start index into reflow_cells_; physical rows: offset WITHIN the line
        std::uint32_t len;   // cell count
        bool wrapped;        // soft-wrap continuation follows (physical rows)
        bool from_live;      // originated in the live grid (logical lines)
        std::uint32_t line = 0;  // source logical-line index (physical rows only)
        bool crop = false;       // a protected prompt row: crop to the new width, never rewrap
        // logical lines: the cells IN PLACE in the old ring (nullptr: in
        // reflow_cells_ at `off`). A hard line that is one row -- nearly every
        // line of a history -- is never copied to the scratch, only painted.
        const Cell *src = nullptr;
        bool wide = true;        // logical lines: may hold a width-2 glyph
    };
    std::vector<Cell> reflow_cells_{};
    std::vector<Span> reflow_lines_{}; // logical lines
    std::vector<Span> reflow_rows_{};  // rewrapped physical rows
    // The new grid is painted HERE (reading the old ring in place), then the
    // two swap. Kept across resizes so its pages are warm: a drag or a zoom
    // storm never page-faults a fresh multi-MB arena per step.
    RowRing reflow_ring_{};
    // Reflow scratch for the log: each re-cut log row's (line id, offset),
    // and the log ids of the lines a reflow appended.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> log_map_{};
    std::vector<std::uint64_t> hist_ids_{};
    bool freeze_always_ = false;   // tests: zero-copy on every resize (see set_freeze_always)
    bool spill_ = true;            // see set_history_spill
    std::size_t spare_ = kHistorySpare;
    bool adapt_ = true;            // the ring grows for narrow output (see set_history_spill)
    bool grown_ = false;           // ... and has: it holds the whole cap
    std::uint32_t recycled_ = 0, recycled_wide_ = 0;   // grown: rows recycled, and how many were wide
    static constexpr std::size_t kNarrowCells = 8;     // a spill batch this narrow a row (mean) grows the ring
    static constexpr std::size_t kWideCells = 32;      // a recycled row this wide counts toward shrinking it
    std::vector<Cell> spill_cells_{};   // the line being spilled (reused)
    // Ring history rows kept before they spill into the log.
    [[nodiscard]] std::size_t ring_spare() const noexcept {
        return spill_ && !grown_ ? std::min(spare_, max_history_) : max_history_;
    }
    // Move the oldest `k` ring history rows into the log, as the lines a
    // reflow would make of them -- painted at this width they read back the
    // cells the ring held.
    void spill_history(std::size_t k);
    // The full ring's history about to spill (`k` rows) or be recycled:
    // grow or shrink the ring as the output's width says (adapt_).
    [[nodiscard]] bool narrow_history(std::size_t k) const noexcept;
    void grow_ring();
    void note_recycled();
    bool pull_history_ = true;     // see set_pull_history_on_resize

    // Soft-wrap flag helpers for the live grid (indexed by visible row). These
    // route straight to the ring so wrapped flags travel with the row on scroll.
    void set_wrapped(std::int32_t row, bool w) noexcept {
        if (row >= 0 && row < size_.rows) ring_.set_view_wrapped(row, w);
    }
    [[nodiscard]] bool wrapped_at(std::int32_t row) const noexcept {
        return row >= 0 && row < size_.rows && ring_.view_wrapped(row);
    }
};

} // namespace toe::term

#endif // TOE_TERM_SCREEN_HPP
