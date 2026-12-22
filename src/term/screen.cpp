// SPDX-License-Identifier: MIT

#include "toe/term/screen.hpp"
#include "toe/term/width.hpp"
#include "toe/term/grapheme.hpp"

#include <algorithm>
#include <cstring>
#include <cassert>
#include <cstdio>
#include <clocale>
#include <cwchar>
#include "toe/core/target.hpp"
#if TOE_ISA_SSE2
#include <emmintrin.h>
#endif

namespace toe::term {

// The grid's bounds keep every size derived from it in range: a history line
// (all of history soft-wrapped into one) has a 32-bit length in the log.
static_assert((std::uint64_t{Screen::kMaxHistory} + Screen::kMaxRows) * Screen::kMaxCols <= 0xFFFF'FFFFu,
              "a logical line must fit LineLog's 32-bit length");

namespace {
// A CSI parameter with a default when absent or zero-as-omitted.
int param_or(std::span<const int> p, std::size_t i, int def) {
    return (i < p.size() && p[i] != 0) ? p[i] : def;
}
int param_raw(std::span<const int> p, std::size_t i, int def) {
    return i < p.size() ? p[i] : def;
}
} // namespace

Screen::Screen(Extent size) : size_{fit_size(size)} {
    scroll_top_ = 0;
    scroll_bottom_ = size_.rows - 1;
    scroll_left_ = 0;
    scroll_right_ = size_.cols - 1;
    lr_margins_ = false;
    ring_.reset(size_.rows, size_.cols, ring_spare(), Cell{});
    reset_epochs();
    reset_tab_stops();
}

void Screen::reset_tab_stops() {
    tab_stops_.assign(static_cast<std::size_t>(std::max(size_.cols, 1)), false);
    for (std::int32_t c = 0; c < size_.cols; c += 8) {
        tab_stops_[static_cast<std::size_t>(c)] = true;
    }
}

void Screen::set_max_history(std::size_t lines) {
    lines = std::min(lines, kMaxHistory);
    if (lines == max_history_) return;
    max_history_ = lines;
    // The alt screen has no scrollback, so only the primary ring is re-capped;
    // the new cap applies to the primary buffer when it's swapped back in.
    if (!on_alt_) {
        const std::int64_t top_abs =
            static_cast<std::int64_t>(hist_rows()) - scroll_offset_;
        const std::int64_t before = static_cast<std::int64_t>(hist_rows());
        // Ring rows past the new spare move to the log first (kept, not
        // dropped): the cap below then takes the OLDEST history.
        if (spill_ && ring_.scrollback() > ring_spare()) spill_history(ring_.scrollback() - ring_spare());
        ring_.resize_keep(size_.rows, size_.cols, ring_spare(), blank_cell());
        // the log holds the OLDEST history: it gives way first
        if (hist_rows() > max_history_) log_.evict_rows(std::min<std::uint64_t>(log_.rows(), hist_rows() - max_history_));
        // pictures on history rows no longer kept go with them
        if (!graphics_.empty()) {
            const auto top = -static_cast<std::int64_t>(hist_rows());
            graphics_.remap_rows([&](std::int32_t row) -> std::optional<std::int32_t> {
                if (row < top) return std::nullopt;
                return row;
            });
        }
        if (scroll_offset_ > 0) {
            const std::int64_t dropped = before - static_cast<std::int64_t>(hist_rows());
            scroll_offset_ = static_cast<std::int32_t>(std::clamp<std::int64_t>(
                static_cast<std::int64_t>(hist_rows()) - (top_abs - dropped), 0,
                static_cast<std::int64_t>(hist_rows())));
        }
        stamp_all();
        touch();
    }
}

void Screen::set_history_spill(bool on, std::size_t spare, bool adapt) {
    spare = std::max<std::size_t>(spare, 1);
    if (on == spill_ && spare == spare_ && adapt == adapt_) return;
    spill_ = on;
    spare_ = spare;
    adapt_ = adapt;
    grown_ = false;
    recycled_ = recycled_wide_ = 0;
    // Only the ring's capacity changes; whatever it holds stays (a spare
    // smaller than what it holds spills the difference first).
    if (!on_alt_) {
        if (spill_ && ring_.scrollback() > ring_spare()) spill_history(ring_.scrollback() - ring_spare());
        ring_.resize_keep(size_.rows, size_.cols, ring_spare(), blank_cell());
        stamp_all();
        touch();
    }
}

std::size_t Screen::index(Row r, Col c) const noexcept {
    // Offset into the ring arena for the visible row r. Used by bulk ops.
    return static_cast<std::size_t>(ring_.slot_of(ring_.view_base() +
                                                 static_cast<std::size_t>(r.get()))) *
               static_cast<std::size_t>(size_.cols) +
           static_cast<std::size_t>(c.get());
}

// Pointer to the first cell of visible row r at column c — the bulk-write path
// (put_ascii_run / put) writes contiguous cells through this.
Cell *Screen::cell_ptr(Row r, Col c) noexcept {
    return ring_.view_row(r.get()) + c.get();
}

void Screen::clean_wide_at(Row r, std::int32_t c) noexcept {
    if (c < 0 || c >= size_.cols) return;
    Cell *row = ring_.view_row(r.get());
    if (row[c].width == 2) {           // a wide lead: blank its trailing spacer
        if (c + 1 < size_.cols && row[c + 1].width == 0) {
            row[c + 1] = blank_cell();
            ring_.note_used(r.get(), c + 2);
        }
    } else if (row[c].width == 0) {    // a spacer: blank its wide lead to the left
        if (c - 1 >= 0 && row[c - 1].width == 2) {
            row[c - 1] = blank_cell();
            ring_.note_used(r.get(), c + 1);
        }
    }
}

Cell &Screen::at(Row r, Col c) {
    assert(r.get() >= 0 && r.get() < size_.rows);
    assert(c.get() >= 0 && c.get() < size_.cols);
    stamp(r.get());
    ring_.note_used(r.get(), c.get() + 1); // this cell may be written through the ref
    return ring_.view_row(r.get())[c.get()];
}

void Screen::copy_cell(std::int32_t dr, std::int32_t dc, std::int32_t sr, std::int32_t sc) {
    const Cell v = at(Row{sr}, Col{sc});
    at(Row{dr}, Col{dc}) = v;
    // A moved cell may be half of a wide pair: the row's "no wide glyph"
    // promise (what lets history rows be counted as ceil(len / W)) is off.
    if (v.width != 1) ring_.mark_view_wide(dr);
}

const Cell &Screen::at(Row r, Col c) const {
    assert(r.get() >= 0 && r.get() < size_.rows);
    assert(c.get() >= 0 && c.get() < size_.cols);
    return ring_.view_row(r.get())[c.get()];
}

std::span<const Cell> Screen::row(Row r) const {
    // Viewport row r (0 = top of visible area). When scrolled back, the top
    // scroll_offset_ viewport rows come from history: the log's rows (painted
    // on demand at the current width), then the ring's own scrollback.
    const std::int64_t sabs = static_cast<std::int64_t>(hist_rows()) + r.get() - scroll_offset_;
    if (sabs < 0 || sabs >= total_rows()) {
        scratch_row_.assign(static_cast<std::size_t>(size_.cols), blank_cell());
        return std::span<const Cell>{scratch_row_.data(), static_cast<std::size_t>(size_.cols)};
    }
    const Cell *c = cell_at_abs(sabs, 0);
    return std::span<const Cell>{c, static_cast<std::size_t>(size_.cols)};
}

const Screen::LogRowCache &Screen::log_row(std::int64_t abs) const noexcept {
    const std::size_t slots = static_cast<std::size_t>(std::max(size_.rows, 1)) * 2 + 2;
    if (log_cache_.size() != slots) log_cache_.assign(slots, LogRowCache{});
    const std::uint64_t row = log_.row_base() + static_cast<std::uint64_t>(abs);
    LogRowCache &e = log_cache_[static_cast<std::size_t>(row % slots)];
    if (e.row != row || e.seq != log_.edit_seq() || e.cols != size_.cols) {
        e.row = row;
        e.seq = log_.edit_seq();
        e.cols = size_.cols;
        e.cells.resize(static_cast<std::size_t>(size_.cols));
        (void)log_.paint(static_cast<std::uint64_t>(abs), e.cells.data(), size_.cols, e.soft);
    }
    return e;
}

bool Screen::wrapped_abs(std::int64_t abs_row) const noexcept {
    if (abs_row < 0 || abs_row >= total_rows()) return false;
    const auto lr = static_cast<std::int64_t>(log_rows());
    if (abs_row < lr) return log_row(abs_row).soft;
    return ring_.wrapped_abs(static_cast<std::size_t>(abs_row - lr));
}

void Screen::scroll(std::int32_t delta) {
    const std::int32_t max = static_cast<std::int32_t>(hist_rows());
    scroll_offset_ = std::clamp(scroll_offset_ + delta, 0, max);
    touch();
}

void Screen::scroll_to_bottom() {
    if (scroll_offset_ != 0) {
        scroll_offset_ = 0;
        touch();
    }
}

void Screen::scroll_to_abs_row(std::int64_t abs_row, std::int32_t margin) {
    // viewport_to_abs(vrow) = scrollback - scroll_offset + vrow. Solve for the
    // offset that lands abs_row at viewport row `margin`.
    const std::int64_t sb = static_cast<std::int64_t>(hist_rows());
    const std::int64_t want = sb + margin - abs_row;
    const std::int32_t off = static_cast<std::int32_t>(
        std::clamp<std::int64_t>(want, 0, sb));
    if (off != scroll_offset_) {
        scroll_offset_ = off;
        touch();
    }
}

void Screen::resize(Extent size) { resize(size, -1); }

void Screen::resize(Extent size, std::int64_t keep_from, bool to_end) {
    size = fit_size(size);
    ring_.normalize();   // a region scroll's rotated rows back in ring order (rowring.hpp)
    if (size == size_) return;
    reflow_map_.clear();
    resize_keep_from_ = keep_from;

    // On the alt screen (vim/tmux/htop own the whole grid) reflow is wrong: the
    // app redraws on SIGWINCH and every row — including blank ones — is content
    // it manages, so we crop/pad in place. The PRIMARY screen always goes
    // through reflow: it rewraps on a width change AND trims the trailing blank
    // screen space below the cursor on a height shrink (so a small window
    // doesn't push the prompt up into scrollback). reflow is O(cells) and fast.
    const Extent old_size = size_;
    const bool do_reflow = !on_alt_ && size_.cols > 0 && size_.rows > 0;

    if (do_reflow) {
        const auto hist0 = static_cast<std::int64_t>(log_.rows()) + static_cast<std::int64_t>(ring_.scrollback());
        reflow(old_size, size, keep_from, to_end);
        reflow_pictures(hist0);
    } else {
        // Alt screen: crop/pad in place, anchoring the top-of-viewport to the
        // same absolute row so scroll position doesn't drift.
        const std::int64_t old_view_base = static_cast<std::int64_t>(ring_.view_base());
        const std::int64_t top_abs = old_view_base - scroll_offset_;
        const auto dropped = static_cast<std::int64_t>(ring_.resize_keep(size.rows, size.cols, 0, blank_cell()));
        const std::int64_t new_view_base = static_cast<std::int64_t>(ring_.view_base());
        if (scroll_offset_ > 0) {
            scroll_offset_ = static_cast<std::int32_t>(std::clamp<std::int64_t>(
                new_view_base - (top_abs - dropped), 0, static_cast<std::int64_t>(ring_.scrollback())));
        }
        // A shorter grid drops its top rows: what was on screen moves up by
        // that much, and so does what rides on it -- the pictures (dropped
        // once wholly above the top: this screen has no history) and the
        // cursor, which stays on its text.
        const auto shift = static_cast<std::int32_t>(old_view_base - dropped - new_view_base);
        if (shift != 0) {
            if (!graphics_.empty()) graphics_.scroll(shift, 0, size.rows - 1, false, 0, cell_w_, cell_h_);
            cursor_.row = Row{std::max(cursor_.row.get() + shift, 0)};
        }
        size_ = size;
    }

    // A resize resets the scroll region to the full screen (xterm behavior).
    scroll_top_ = 0;
    scroll_bottom_ = size_.rows - 1;
    scroll_left_ = 0;
    scroll_right_ = size_.cols - 1;
    lr_margins_ = false;
    // Rebuild default tab stops for the new width.
    tab_stops_.assign(static_cast<std::size_t>(std::max(size_.cols, 1)), false);
    for (std::int32_t c = 0; c < size_.cols; c += 8) {
        tab_stops_[static_cast<std::size_t>(c)] = true;
    }
    clamp_cursor();
    reset_epochs();
    // (Line attributes are the rows': a reflow builds its rows single width,
    // the alternate screen's crop keeps each row's.)
    stamp_all();
    touch();
}

// Re-lay the screen for a new size.
//
// History is a LineLog: logical lines, held width-free. So a resize never
// re-wraps it. What is still a GRID is re-laid: the rows the ring pushed into
// history since the last resize, and the live screen; and the log is re-indexed
// for the new width (one pass over line lengths -- no cell of a line without
// wide glyphs is read). Cost: O(rows pushed since the last resize + screen +
// history LINES), never O(history CELLS): a 10k-line scrollback resizes as
// fast as an empty one. The rows the ring pushed join the log zero-copy when
// there are many (the ring's arena is frozen and the lines point into it),
// by copy when few (each history cell is copied at most once, ever).
//
// What a host observes is exactly what the grid reflow produced, its quirks
// included: tests/reflow_oracle_test.cpp pins it bit for bit.
void Screen::reflow(Extent old_size, Extent new_size, std::int64_t keep_from, bool to_end) {
    ring_.normalize();   // it reads the arena as physical rows
    const std::int32_t ocols = old_size.cols, ncols = new_size.cols, nrows = new_size.rows;
    if (log_.width() != ocols) log_.set_width(ocols);
    const std::int64_t old_hist = static_cast<std::int64_t>(hist_rows());
    const bool was_scrolled = scroll_offset_ > 0;
    const std::int64_t anchor_abs = old_hist - scroll_offset_;
    reflow_cells_.clear();
    reflow_lines_.clear();
    reflow_rows_.clear();

    // How much of physical row `rowp` belongs to its logical line, trimming
    // trailing blanks on a HARD (non-wrapped) row. `next`: the following
    // physical row (nullptr if none), to tell a wide glyph's wrap padding
    // from a real space. `pad_spacer`: a wide LEAD left at the end needs its
    // width-0 spacer re-synthesised (see append_row).
    struct Cut { std::int32_t len; bool pad_spacer; };
    const auto cut = [](const Cell *rowp, std::int32_t cols, bool wrapped, const Cell *next) -> Cut {
        std::int32_t len = cols;
        if (!wrapped) {
            while (len > 0 && rowp[len - 1].blank()) --len;
        } else {
            // A soft-wrapped row can still end in blanks that are NOT content:
            // when a double-width glyph won't fit the last column, the terminal
            // leaves it empty and wraps. Those padding cells are an artifact of
            // the OLD width, so carrying them into the arena injected blanks
            // into the middle of the logical line on every rewrap. Trim them,
            // at most one column, and ONLY when the next row really starts with
            // a wide glyph: a plain space that happened to land in the last
            // column is text ("12th Gen Intel" must not become "12th GenIntel").
            if (len > 0 && rowp[len - 1].blank() && next != nullptr && next[0].width == 2) --len;
        }
        return {len, len > 0 && rowp[len - 1].width == 2};
    };
    // Append a row's cut into reflow_cells_ (a line that spans rows). A wide
    // LEAD keeps its width-0 spacer: the pair is one glyph, and the spacer can
    // be lost when it sat in a trimmed column, so re-synthesise it.
    const auto append_row = [&](const Cell *rowp, Cut c) -> std::uint32_t {
        reflow_cells_.insert(reflow_cells_.end(), rowp, rowp + c.len);
        if (c.pad_spacer) {
            Cell spacer{};
            spacer.pen = rowp[c.len - 1].pen;
            spacer.width = 0;
            reflow_cells_.push_back(spacer);
            return static_cast<std::uint32_t>(c.len) + 1u;
        }
        return static_cast<std::uint32_t>(c.len);
    };
    // One logical line under construction. It stays IN PLACE -- `first`
    // plus `run` cells laid row-major in the ring arena -- while every row so
    // far was cut to its full width and the next lies in the next slot (a
    // soft-wrapped line in a history: nearly all of them). Only a break in
    // that (a trim, a spacer to synthesise, a row elsewhere) copies it out.
    // `next_slot`: where an in-place continuation must lie (nullptr: none).
    struct Open {
        bool have = false;
        const Cell *first = nullptr;
        std::uint32_t run = 0;         // cells in place from `first` (while !joined)
        bool tail_spacer = false;      // the in-place run ends in a cut that needs a spacer
        const Cell *next_slot = nullptr;
        bool joined = false;
        std::uint32_t off = 0;
        bool wide = false;
        [[nodiscard]] std::uint32_t len(const std::vector<Cell> &cells) const noexcept {
            if (!have) return 0;
            if (joined) return static_cast<std::uint32_t>(cells.size()) - off;
            return run + (tail_spacer ? 1u : 0u);
        }
    };
    Open open;
    const Cell *const arena0 = ring_.arena_data();
    const Cell *const arena_end = arena0 + ring_.cap_slots() * static_cast<std::size_t>(ocols);
    // The physical row after `rowp` in the ring, or nullptr when rowp is not
    // a ring row or is its last slot: an in-place run never wraps, so it is
    // one flat span (the re-wrap and paint read it so).
    const auto slot_after = [&](const Cell *rowp) -> const Cell * {
        if (rowp < arena0 || rowp >= arena_end) return nullptr;
        const Cell *n = rowp + ocols;
        return n >= arena_end ? nullptr : n;
    };
    // Copy the in-place run out (the line can no longer be read in place).
    const auto join = [&]() {
        if (open.joined) return;
        open.off = static_cast<std::uint32_t>(reflow_cells_.size());
        // the run is flat: whole rows of `ocols` then a partial, contiguous
        reflow_cells_.insert(reflow_cells_.end(), open.first, open.first + open.run);
        if (open.tail_spacer) {
            Cell spacer{};
            spacer.pen = reflow_cells_.back().pen;
            spacer.width = 0;
            reflow_cells_.push_back(spacer);
        }
        open.joined = true;
    };
    const auto add_row = [&](const Cell *rowp, Cut c, bool wide) -> std::uint32_t {
        const bool full = c.len == ocols && !c.pad_spacer;
        if (!open.have) {
            open = Open{};
            open.have = true;
            open.first = rowp;
            open.run = static_cast<std::uint32_t>(c.len);
            open.tail_spacer = c.pad_spacer;
            open.next_slot = full ? slot_after(rowp) : nullptr;
            open.wide = wide;
            return 0;
        }
        open.wide = open.wide || wide;
        if (!open.joined && open.next_slot == rowp && !open.tail_spacer) {   // continues in place
            const std::uint32_t at = open.run;
            open.run += static_cast<std::uint32_t>(c.len);
            open.tail_spacer = c.pad_spacer;
            open.next_slot = full ? slot_after(rowp) : nullptr;
            return at;
        }
        join();
        const std::uint32_t at = static_cast<std::uint32_t>(reflow_cells_.size()) - open.off;
        (void)append_row(rowp, c);
        return at;
    };
    const auto close_line = [&](bool from_live, bool crop) {
        if (!open.have) return;
        if (!open.joined && open.tail_spacer) join();
        Span ln{0, open.len(reflow_cells_), false, from_live};
        ln.crop = crop;
        ln.wide = open.wide;
        if (open.joined) ln.off = open.off;
        else ln.src = open.first;
        reflow_lines_.push_back(ln);
        open = Open{};
    };
    const auto settle_spacer = [&]() {
        if (open.have && !open.joined && open.tail_spacer) join();
    };
    const auto line_cells = [&](const Span &ln) -> const Cell * {
        return ln.src != nullptr ? ln.src : reflow_cells_.data() + ln.off;
    };

    // A. The log's OPEN line (its last row soft-wraps into the ring) joins
    //    the grid's rows below it: paint its rows at the old width -- exactly
    //    the rows the grid reflow would have gathered -- and take it out.
    std::vector<Cell> trows;
    std::size_t tcount = 0;
    if (log_.open()) {
        const std::uint64_t r1 = log_.rows();
        const std::int64_t f = log_.first_row(log_.next_id() - 1);
        const std::uint64_t from = f < 0 ? 0 : static_cast<std::uint64_t>(f);
        tcount = static_cast<std::size_t>(r1 - from);
        trows.resize(tcount * static_cast<std::size_t>(ocols));
        for (std::size_t k = 0; k < tcount; ++k) {
            bool soft = false;
            (void)log_.paint(from + k, trows.data() + k * static_cast<std::size_t>(ocols), ocols, soft);
        }
        log_.drop_back_rows(tcount);
    }
    // B. The log's closed lines, re-cut at the old width as the grid reflow
    //    re-cut every history row (a no-op for lines without wide glyphs or
    //    trailing blanks). Their rows' (line, offset) go to the row map.
    log_map_.clear();
    log_.recut(log_map_);

    // C. Gather the open line's rows, the ring's history and the live grid
    //    into logical lines. Where each OLD row went: (line, cell offset).
    struct RowAt { std::uint32_t line; std::uint32_t off; };
    std::vector<RowAt> row_at;
    const std::size_t rh = ring_.scrollback();
    row_at.reserve(tcount + rh + static_cast<std::size_t>(old_size.rows));
    const std::size_t hn = tcount + rh;
    const auto hrow = [&](std::size_t i) -> const Cell * {
        return i < tcount ? trows.data() + i * static_cast<std::size_t>(ocols) : ring_.abs_row(i - tcount);
    };
    for (std::size_t i = 0; i < hn; ++i) {
        const Cell *rowp = hrow(i);
        const bool from_log = i < tcount;
        const bool wrapped = from_log ? true : ring_.wrapped_abs(i - tcount);
        const Cell *next = i + 1 < hn ? hrow(i + 1) : (old_size.rows > 0 ? ring_.view_row(0) : nullptr);
        // Past a ring row's written high-water every cell is the fill: a hard
        // row's trailing-blank scan starts there (only when the fill IS blank).
        const std::int32_t used = (!from_log && ring_.fill_is_blank())
                                      ? static_cast<std::int32_t>(ring_.used_abs(i - tcount)) : ocols;
        const std::uint32_t line = static_cast<std::uint32_t>(reflow_lines_.size());
        const std::uint32_t at = add_row(rowp, cut(rowp, wrapped ? ocols : used, wrapped, next),
                                         from_log || ring_.wide_abs(i - tcount));
        row_at.push_back({line, at});
        if (!wrapped) {
            settle_spacer();
            close_line(false, false);
        }
    }
    // Lines closed so far are history; one still open continues into the grid.
    const std::size_t H = reflow_lines_.size();

    const std::int32_t cur_row = cursor_.row.get();
    std::size_t cursor_line = 0;
    std::int32_t cursor_col_in_line = 0;
    {
        // The live grid's meaningful content ends at the last non-blank row or
        // the cursor row, whichever is lower: rows below are empty screen, not
        // content (collecting them would push the prompt up on a shrink).
        std::int32_t last_meaningful = cur_row;
        for (std::int32_t r = old_size.rows - 1; r > last_meaningful; --r) {
            bool blank = true;
            const Cell *rowp = ring_.view_row(r);
            for (std::int32_t c = 0; c < ocols; ++c) {
                if (!rowp[c].blank()) { blank = false; break; }
            }
            if (!blank || wrapped_at(r)) { last_meaningful = r; break; }
        }
        const std::int32_t live_rows = last_meaningful + 1;
        // The protected prompt: live rows [protect_row, cur_row] (see resize());
        // a live region: [protect_row, the last live row].
        const std::int32_t protect_row =
            (keep_from >= old_hist && keep_from - old_hist <= cur_row) ? static_cast<std::int32_t>(keep_from - old_hist) : -1;
        const std::int32_t protect_end = to_end ? live_rows - 1 : cur_row;
        for (std::int32_t r = 0; r < live_rows; ++r) {
            const bool crop = protect_row >= 0 && r >= protect_row && r <= protect_end;
            if (crop && open.have) {
                settle_spacer();
                close_line(true, false);
            }
            const bool wrapped = crop ? false : wrapped_at(r);
            const Cell *rowp = ring_.view_row(r);
            const std::uint32_t line = static_cast<std::uint32_t>(reflow_lines_.size());
            const std::uint32_t at = add_row(rowp, cut(rowp, ocols, wrapped, r + 1 < live_rows ? ring_.view_row(r + 1) : nullptr),
                                             ring_.wide_abs(ring_.view_base() + static_cast<std::size_t>(r)));
            if (r == cur_row) {
                cursor_line = line;
                cursor_col_in_line = static_cast<std::int32_t>(at) + cursor_.col.get();
            }
            row_at.push_back({line, at});
            if (!wrapped) {
                settle_spacer();
                close_line(true, crop);
            }
        }
        settle_spacer();
        close_line(true, false);
    }

    // D. History lines join the log. Many ring rows: freeze the ring's arena
    //    and reference one-row lines in place (zero-copy); few: copy (the ring
    //    keeps its arena, and no mostly-empty arena is kept alive). Spilling:
    //    always copy -- the ring holds a few hundred rows at most, and owned
    //    lines pack, where in-place ones would pin the arena at 24 B a cell.
    const Cell *arena = ring_.arena_data();
    const std::size_t arena_cells = ring_.cap_slots() * static_cast<std::size_t>(ocols);
    std::shared_ptr<LineLog::Frozen> frozen;
    if (rh > 0 && ((!spill_ && rh * 4 >= ring_.cap_slots()) || freeze_always_)) {
        frozen = std::make_shared<LineLog::Frozen>();
        frozen->data = arena;
        frozen->cap = ring_.cap_slots();
        frozen->cols = ocols;
    }
    hist_ids_.resize(H);
    for (std::size_t li = 0; li < H; ++li) {
        const Span &ln = reflow_lines_[li];
        if (frozen && ln.src != nullptr && ln.src >= arena && ln.src < arena + arena_cells) {
            const auto at = static_cast<std::size_t>(ln.src - arena);
            hist_ids_[li] = log_.push_inplace(frozen, at / static_cast<std::size_t>(ocols), ln.len, false, ln.wide);
        } else {
            hist_ids_[li] = log_.push_owned(line_cells(ln), ln.len, false, ln.wide);
        }
    }

    // E. The log at the new width: one pass over its lines. P0 history rows
    //    precede the grid's lines (before the cap and the pull below).
    log_.set_width(ncols);
    const std::int64_t P0 = static_cast<std::int64_t>(log_.rows());
    const std::int64_t nc = std::max(ncols, 1);

    // F. Re-wrap the grid's lines at the new width into row Spans.
    std::vector<std::int64_t> first_live(reflow_lines_.size() - H, 0);
    std::int32_t new_cursor_row = 0, new_cursor_col = 0;
    bool cursor_placed = false;
    for (std::size_t li = H; li < reflow_lines_.size(); ++li) {
        const Span ln = reflow_lines_[li];
        const Cell *cells = line_cells(ln);
        first_live[li - H] = static_cast<std::int64_t>(reflow_rows_.size());
        if (ln.crop) {   // a protected prompt row: exactly one row, cropped
            const std::uint32_t take = std::min<std::uint32_t>(static_cast<std::uint32_t>(ncols), ln.len);
            if (ln.from_live && li == cursor_line && !cursor_placed) {
                new_cursor_row = static_cast<std::int32_t>(reflow_rows_.size());
                new_cursor_col = std::clamp(cursor_col_in_line, 0, ncols - 1);
                cursor_placed = true;
            }
            reflow_rows_.push_back({0, take, false, ln.from_live, static_cast<std::uint32_t>(li)});
            continue;
        }
        std::uint32_t off = 0;
        do {   // an empty line still yields one (blank) row
            const std::uint32_t take =
                LineLog::take_at([&](std::uint32_t i) -> const Cell & { return cells[i]; }, ln.len, off, ncols);
            const bool more = (off + take) < ln.len;
            if (ln.from_live && li == cursor_line && !cursor_placed) {
                const std::int32_t col = cursor_col_in_line;
                if (col >= static_cast<std::int32_t>(off) &&
                    (col < static_cast<std::int32_t>(off + static_cast<std::uint32_t>(ncols)) || !more)) {
                    new_cursor_row = static_cast<std::int32_t>(reflow_rows_.size());
                    new_cursor_col = std::clamp(col - static_cast<std::int32_t>(off), 0, ncols - 1);
                    cursor_placed = true;
                }
            }
            reflow_rows_.push_back({off, take, more, ln.from_live, static_cast<std::uint32_t>(li)});
            off += take;
        } while (off < ln.len);
    }
    if (!cursor_placed && !reflow_rows_.empty()) {
        new_cursor_row = static_cast<std::int32_t>(reflow_rows_.size()) - 1;
        new_cursor_col = 0;
    }
    const std::int64_t T = static_cast<std::int64_t>(reflow_rows_.size());
    // The live grid is the last `nrows` rows of everything: history rows come
    // DOWN into it when the grid's lines are short (pull -- unless the pty
    // repaints the viewport itself: then they stay history and the spare rows
    // are blank below), the grid's top rows go UP into history when they are
    // long (ovf).
    const std::int64_t ovf = std::max<std::int64_t>(0, T - nrows);
    const std::int64_t pull = pull_history_ ? std::min<std::int64_t>(std::max<std::int64_t>(0, nrows - T), P0) : 0;
    const std::int64_t live_first_raw = P0 - pull + ovf;   // history rows before the cap

    // Raw (pre-cap) new rows of the lines the row map and the anchor need.
    const auto raw_live = [&](std::size_t li, std::uint32_t off) -> std::int64_t {
        if (li >= reflow_lines_.size()) return P0 + T;
        if (li < H) return log_.first_row(hist_ids_[li]) + static_cast<std::int64_t>(off) / nc;
        return P0 + first_live[li - H] + (reflow_lines_[li].crop ? 0 : static_cast<std::int64_t>(off) / nc);
    };
    std::vector<std::int64_t> raw(log_map_.size() + row_at.size());
    for (std::size_t k = 0; k < log_map_.size(); ++k)
        raw[k] = log_.first_row(log_map_[k].first) + static_cast<std::int64_t>(log_map_[k].second) / nc;
    for (std::size_t k = 0; k < row_at.size(); ++k)
        raw[log_map_.size() + k] = raw_live(row_at[k].line, row_at[k].off);

    // G. The scroll anchor: the logical line at the viewport's top, found by
    //    counting old rows per line as ceil(len / old cols) -- the grid
    //    reflow's own (approximate, for wide lines) count, kept exactly.
    std::int64_t anchor_raw = 0;
    if (was_scrolled) {
        std::int64_t acc = 0;
        bool found = false, any = false;
        const auto oldrows = [&](std::uint32_t len) -> std::int64_t {
            return len == 0 ? 1 : (static_cast<std::int64_t>(len) + ocols - 1) / ocols;
        };
        log_.each_line([&](std::uint64_t id, std::uint32_t len) {
            if (found) return;
            any = true;
            anchor_raw = log_.first_row(id);
            if (anchor_abs < acc + oldrows(len)) { found = true; return; }
            acc += oldrows(len);
        });
        for (std::size_t li = H; !found && li < reflow_lines_.size(); ++li) {
            any = true;
            anchor_raw = P0 + first_live[li - H];
            if (anchor_abs < acc + oldrows(reflow_lines_[li].len)) found = true;
            acc += oldrows(reflow_lines_[li].len);
        }
        if (!any) anchor_raw = 0;
    }

    // H. Paint the new live grid -- pulled history rows, then the grid's rows
    //    -- and move the grid's overflow into the log.
    size_ = new_size;
    RowRing &out = reflow_ring_;
    out.reset_with_history(nrows, ncols, ring_spare(), 0, Cell{});
    std::int32_t r = 0;
    for (std::int64_t k = 0; k < pull; ++k, ++r) {
        bool soft = false;
        const std::uint32_t n = log_.paint(static_cast<std::uint64_t>(P0 - pull + k), out.view_row(r), ncols, soft);
        out.note_used(r, static_cast<std::int32_t>(n));
        out.set_view_wrapped(r, soft);
        out.set_view_wide(r, true);
    }
    if (pull > 0) log_.drop_back_rows(static_cast<std::uint64_t>(pull));
    for (std::int64_t i = ovf; i < T && r < nrows; ++i, ++r) {
        const Span &sp = reflow_rows_[static_cast<std::size_t>(i)];
        const Span &ln = reflow_lines_[sp.line];
        Cell *dst = out.view_row(r);
        const std::uint32_t len = std::min<std::uint32_t>(sp.len, static_cast<std::uint32_t>(ncols));
        std::memcpy(dst, line_cells(ln) + sp.off, static_cast<std::size_t>(len) * sizeof(Cell));
        std::fill(dst + len, dst + ncols, Cell{});
        out.note_used(r, static_cast<std::int32_t>(len));
        out.set_view_wrapped(r, sp.wrapped);
        out.set_view_wide(r, ln.wide);
    }
    for (; r < nrows; ++r) {
        Cell *dst = out.view_row(r);
        std::fill(dst, dst + ncols, Cell{});
        out.set_view_wrapped(r, false);
        out.set_view_wide(r, false);
    }
    for (std::int64_t i = 0; i < ovf;) {
        const std::uint32_t L = reflow_rows_[static_cast<std::size_t>(i)].line;
        std::int64_t j = i;
        while (j < ovf && reflow_rows_[static_cast<std::size_t>(j)].line == L) ++j;
        const Span &ln = reflow_lines_[L];
        const bool straddle = j < T && reflow_rows_[static_cast<std::size_t>(j)].line == L;
        if (straddle) {   // its head goes up, OPEN: it soft-wraps into the grid's top
            (void)log_.push_owned(line_cells(ln), reflow_rows_[static_cast<std::size_t>(j)].off, true, ln.wide);
        } else {
            (void)log_.push_owned(line_cells(ln), ln.crop ? reflow_rows_[static_cast<std::size_t>(i)].len : ln.len, false, ln.wide);
        }
        i = j;
    }

    // I. The cap, in rows at the new width: the oldest go.
    const std::int64_t hist = static_cast<std::int64_t>(log_.rows());
    const std::int64_t E = std::max<std::int64_t>(0, hist - static_cast<std::int64_t>(max_history_));
    if (E > 0) log_.evict_rows(static_cast<std::uint64_t>(E));

    // J. The new grid goes live; the old ring is the spare. If the log holds
    //    rows in its arena, the arena is frozen there.
    std::swap(ring_, reflow_ring_);
    ring_.continue_history_seq(reflow_ring_.history_seq());
    if (frozen && frozen.use_count() > 1) frozen->owner = reflow_ring_.take_storage();

    // K. Old absolute row -> new: the grid reflow's map, minus the cap.
    reflow_map_.resize(raw.size());
    for (std::size_t k = 0; k < raw.size(); ++k) reflow_map_[k] = raw[k] - E < 0 ? -1 : raw[k] - E;

    // L. Scroll position: the same logical line back at the viewport's top.
    const std::int64_t H2 = static_cast<std::int64_t>(log_.rows());
    scroll_offset_ = was_scrolled ? static_cast<std::int32_t>(std::clamp<std::int64_t>(live_first_raw - anchor_raw, 0, H2)) : 0;
    cursor_.row = Row{std::clamp(static_cast<std::int32_t>(pull - ovf) + new_cursor_row, 0, std::max(nrows - 1, 0))};
    cursor_.col = Col{std::clamp(new_cursor_col, 0, std::max(ncols - 1, 0))};
    wrap_pending_ = false;
}

void Screen::clamp_cursor() noexcept {
    cursor_.row = Row{std::clamp(cursor_.row.get(), 0, size_.rows - 1)};
    cursor_.col = Col{std::clamp(cursor_.col.get(), 0, size_.cols - 1)};
}

// --- the reduction ---------------------------------------------------------

void Screen::apply(const vt::Action &action, Cmds &out) {
    pending_ = &out; // query handlers push effects here for the duration of this call
    std::visit(
        [&](auto &&a) {
            using T = std::decay_t<decltype(a)>;
            if constexpr (std::is_same_v<T, vt::Print>) {
                put(a.cp);
            } else if constexpr (std::is_same_v<T, vt::PrintRun>) {
                put_ascii_run(a.text);
            } else if constexpr (std::is_same_v<T, vt::Execute>) {
                execute(a.byte);
            } else if constexpr (std::is_same_v<T, vt::CsiDispatch>) {
                csi(a);
            } else if constexpr (std::is_same_v<T, vt::EscDispatch>) {
                esc(a);
            } else if constexpr (std::is_same_v<T, vt::OscDispatch>) {
                // OSC (title, clipboard, colour queries) is handled by the
                // owning Terminal (which knows the palette); ignored here.
            } else if constexpr (std::is_same_v<T, vt::DcsDispatch>) {
                // Sixel is DCS <numeric params> q — a bare 'q' final preceded
                // only by digits/';'. XTGETTCAP ('+q') and DECRQSS ('$q') also
                // end in 'q' but carry an intermediate ('+'/'$'), so route by
                // checking the char before the final.
                const bool is_sixel =
                    !a.prefix.empty() && a.prefix.back() == 'q' &&
                    (a.prefix.size() == 1 ||
                     (a.prefix[a.prefix.size() - 2] >= '0' && a.prefix[a.prefix.size() - 2] <= '9') ||
                     a.prefix[a.prefix.size() - 2] == ';');
                if (is_sixel) {
                    if (graphics_.handle_sixel(a.prefix, a.data, gfx_context(), decsdm_)) {
                        cursor_past_picture();
                        touch();
                    }
                } else {
                    dcs(a.prefix, a.data);
                }
            } else if constexpr (std::is_same_v<T, vt::ApcDispatch>) {
                // Kitty graphics: anchored at the cursor's cell.
                std::string response;
                if (graphics_.handle_apc(a.data, gfx_context(), &response)) {
                    cursor_past_picture();
                    touch();
                }
                if (!response.empty()) reply(std::move(response));
            }
        },
        action);
    // REP repeats the graphic character printed RIGHT before it: any other
    // control or sequence in between -- REP itself included -- leaves it
    // nothing to repeat (xterm doparsing: lastchar is reset whenever the
    // parser returns to ground on anything but a printed character).
    if (!std::holds_alternative<vt::Print>(action) && !std::holds_alternative<vt::PrintRun>(action)) last_char_ = 0;
    pending_ = nullptr;
}

namespace {
// Display width of a codepoint: 2 for double-width (CJK, emoji, fullwidth),
// 0 for combining/zero-width marks, 1 otherwise. Uses a fast built-in range
// table (toe/term/width.hpp) — NOT libc wcwidth(), which is locale-dependent
// and slow enough to dominate parse time under CJK/emoji floods.
int char_width(char32_t cp) {
    return codepoint_width(cp);
}
} // namespace

// Bulk write of a printable-ASCII run — the flood hot path. Fills as many chars
// as fit within the current row's [left,right] margin in one stamped span, then
// hands the boundary char to put() (which wraps) and continues. This collapses
// the per-char variant/visit/apply overhead into one call per parser run.
void Screen::put_ascii_run(std::string_view ascii) {
    std::size_t i = 0;
    const std::size_t n = ascii.size();
    while (i < n) {
        // The general path handles a pending wrap, a non-default charset, or
        // insert mode (each glyph shifts the line).
        if (wrap_pending_ || charset_g0_ != Charset::Ascii || charset_use_g1_ || insert_mode_ || prepend_pending_) {
            put(static_cast<char32_t>(ascii[i++]));
            continue;
        }
        const std::int32_t r = cursor_.row.get();
        const std::int32_t right = right_bound();
        std::int32_t col = cursor_.col.get();
        if (col > right) { put(static_cast<char32_t>(ascii[i++])); continue; }
        // How many chars fit from `col` up to and including the right margin?
        const std::size_t room = static_cast<std::size_t>(right - col); // advance-without-wrap
        const std::size_t take = std::min(room, n - i);
        if (take > 0) {
            stamp(r);
            Cell *row = ring_.view_row(r);   // once: each lookup is the ring's slot arithmetic
            Cell *base = row + col;
            // Boundary wide-pair cleanup (the run writes width-1 over [col,
            // col+take)): if it STARTS on a spacer, blank the orphaned wide lead
            // just left of it; if the cell just PAST the run is a spacer, blank
            // it (its lead is being overwritten). Otherwise a prompt redrawing
            // ASCII over old CJK leaves half-glyph orphans (gaps / stale cells).
            if (base[0].width == 0 && col > 0) {
                Cell *lead = row + (col - 1);
                if (lead->width == 2) *lead = blank_cell();
            }
            const std::int32_t endc = col + static_cast<std::int32_t>(take);
            if (endc < size_.cols) {
                Cell *after = row + endc;
                if (after->width == 0) *after = blank_cell();
            }
            // One template cell (pen, width, link) built once per span, held
            // in three registers; each cell is three 8-byte stores with its
            // char merged into the first word (cp is the low 4 bytes). Not a
            // template on the stack patched per cell: a 4-byte store then a
            // 16-byte reload of it can't be store-forwarded, ~12 cycles a cell.
            const Cell tmpl{U' ', pen_, 1, 0, cur_link_};
            static_assert(offsetof(Cell, cp) == 0 && sizeof(Cell) == 3 * sizeof(std::uint64_t));
            std::uint64_t w[3];
            std::memcpy(w, &tmpl, sizeof w);
            const std::uint64_t hi = w[0] & ~std::uint64_t{0xffffffff};
            const unsigned char *src = reinterpret_cast<const unsigned char *>(ascii.data() + i);
            auto *dst = reinterpret_cast<unsigned char *>(base);
            for (std::size_t k = 0; k < take; ++k, dst += sizeof(Cell)) {
                const std::uint64_t w0 = hi | src[k];
                std::memcpy(dst, &w0, 8);
                std::memcpy(dst + 8, &w[1], 8);
                std::memcpy(dst + 16, &w[2], 8);
            }
            ring_.note_used(r, endc + (endc < size_.cols ? 1 : 0));
            last_char_ = static_cast<char32_t>(ascii[i + take - 1]);
            i += take;
            cursor_.col = Col{col + static_cast<std::int32_t>(take)};
            ++generation_;
        }
        // Now cursor is at the right margin (or run exhausted). One more char
        // via put() writes the margin cell and sets wrap_pending_.
        if (i < n) put(static_cast<char32_t>(ascii[i++]));
    }
}

// Bulk write of decoded non-ASCII text -- a CJK, box-drawing or symbol run.
// Each codepoint that starts a cluster of its own and fits before the right
// margin goes straight into its cell (and a wide one's spacer); put() takes
// the rest: a mark or joiner (it joins the cluster before it), the glyph at
// the margin (it wraps), insert mode (it shifts the line). Same cells as a
// put() per codepoint, a third of the work.
void Screen::put_text(std::span<const char32_t> text) {
    std::size_t i = 0;
    const std::size_t n = text.size();
    while (i < n) {
        if (wrap_pending_ || insert_mode_ || prepend_pending_) {
            put(text[i++]);
            continue;
        }
        const std::int32_t r = cursor_.row.get();
        const std::int32_t right = right_bound();
        const std::int32_t c0 = cursor_.col.get();
        Cell *row = ring_.view_row(r);
        // A run starting on a wide glyph's spacer orphans its lead (read now,
        // before the run overwrites the spacer).
        const bool orphan_lead = row[c0].width == 0 && c0 > 0 && row[c0 - 1].width == 2;
        const Cell tmpl{U' ', pen_, 1, 0, cur_link_};
        // The three widths' cells as words, built once a span: a glyph is
        // three 8-byte stores with its code point merged into the first (a
        // template patched in place is a 4-byte store then a 24-byte reload,
        // which can't be store-forwarded: ~12 cycles a cell).
        static_assert(offsetof(Cell, cp) == 0 && sizeof(Cell) == 3 * sizeof(std::uint64_t));
        std::uint64_t one[3], two[3], pad[3];
        {
            Cell t = tmpl;
            std::memcpy(one, &t, sizeof one);
            t.width = 2;
            std::memcpy(two, &t, sizeof two);
            t.width = 0;
            std::memcpy(pad, &t, sizeof pad);
        }
        const std::uint64_t hi = one[0] & ~std::uint64_t{0xffffffff};
#if TOE_ISA_SSE2
        // ...and as 16-byte lanes: a wide glyph (its lead and spacer, 48
        // bytes) is three stores, a narrow one a store and a half.
        const __m128i one01 = _mm_set_epi64x(static_cast<long long>(one[1]), static_cast<long long>(hi));
        const __m128i two01 = _mm_set_epi64x(static_cast<long long>(two[1]), static_cast<long long>(hi));
        const __m128i two2pad0 = _mm_set_epi64x(static_cast<long long>(pad[0]), static_cast<long long>(two[2]));
        const __m128i pad12 = _mm_set_epi64x(static_cast<long long>(pad[2]), static_cast<long long>(pad[1]));
#endif
        std::int32_t c = c0;
        bool wide = false;
        while (i < n) {
            const char32_t cp = text[i];
            int w;
            if (cp - 0x4E00u < 0x5200u) {
                w = 2;   // CJK Unified Ideographs: wide, and every one starts a cluster
            } else if (cp - 0xAC00u < 11172u && c > c0 && text[i - 1] - 0xAC00u < 11172u) {
                w = 2;   // a Hangul syllable after one this loop wrote: wide, its own cluster (GB6-8)
            } else {
                // A codepoint that may continue a cluster (a Hangul syllable,
                // a mark): when the cluster before it is a lone base (one this
                // loop just wrote, or a cell without marks) the pair decides
                // here, as join_cluster would -- a Korean flood stays on this
                // path instead of a put() and a cluster walk per glyph.
                if (grapheme_clusters_ && cp >= 0x300) {
                    const grapheme::Lead lead = grapheme::lead_of(cp);
                    if (lead.prepend) break;   // put() gives it a cell that takes what follows
                    if (lead.may_continue) {
                        char32_t base = 0;
                        if (c > c0) base = text[i - 1];
                        else if (c0 > 0) {
                            const Cell *t = &row[c0 - 1];
                            if (t->width == 0 && c0 > 1) --t;
                            if (t->width != 0) {
                                if (t->marks != 0) break;   // a cluster with marks: put() walks it
                                base = t->cp;
                            }
                        }
                        // (a Hangul syllable after a syllable: never one cluster)
                        const bool syllables = cp - 0xAC00u < 11172u && base - 0xAC00u < 11172u;
                        if (base != 0 && !syllables && grapheme::continues(base, {}, cp)) break;
                    }
                }
                w = char_width(cp);
                if (w == 0) break;
            }
            if (c + w > right) break;
            auto *dst = reinterpret_cast<unsigned char *>(row + c);
#if TOE_ISA_SSE2
            const __m128i g = _mm_cvtsi32_si128(static_cast<int>(cp));
            if (w == 2) {
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_or_si128(two01, g));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + 16), two2pad0);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + 32), pad12);
                wide = true;
            } else {
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_or_si128(one01, g));
                std::memcpy(dst + 16, &one[2], 8);
            }
#else
            const std::uint64_t w0 = hi | static_cast<std::uint32_t>(cp);
            std::memcpy(dst, &w0, 8);
            if (w == 2) {
                std::memcpy(dst + 8, &two[1], 8);
                std::memcpy(dst + 16, &two[2], 8);
                std::memcpy(dst + 24, &pad[0], 8);
                std::memcpy(dst + 32, &pad[1], 8);
                std::memcpy(dst + 40, &pad[2], 8);
                wide = true;
            } else {
                std::memcpy(dst + 8, &one[1], 8);
                std::memcpy(dst + 16, &one[2], 8);
            }
#endif
            c += w;
            ++i;
        }
        if (c > c0) {
            stamp(r);
            if (orphan_lead) row[c0 - 1] = blank_cell();
            std::int32_t used = c;
            // The cell past the run, if a spacer, lost its lead to the run.
            if (c < size_.cols && row[c].width == 0) {
                row[c] = blank_cell();
                used = c + 1;
            }
            ring_.note_used(r, used);
            if (wide) ring_.mark_view_wide(r);
            last_char_ = text[i - 1];
            cursor_.col = Col{c};
            ++generation_;
        }
        if (i < n) put(text[i++]);
    }
}

namespace {
// Append one codepoint to `out` as UTF-8.
void push_utf8(std::string &out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}
} // namespace

std::uint16_t Screen::intern_marks(const std::u32string &seq) {
    if (const auto it = marks_at_.find(seq); it != marks_at_.end()) return it->second;
    if (marks_.size() >= kMaxMarks) return 0; // table full; drop rather than corrupt
    marks_.push_back(seq);
    const auto idx = static_cast<std::uint16_t>(marks_.size());
    marks_at_.emplace(seq, idx);
    return idx;
}

void Screen::attach_mark(char32_t cp) {
    // The mark belongs to the last glyph written. Normally that's the cell left
    // of the cursor; if a wrap is pending the cursor still sits on it, and a
    // wide glyph puts a spacer in between.
    std::int32_t col = wrap_pending_ ? cursor_.col.get() : cursor_.col.get() - 1;
    if (col < 0 || col >= size_.cols) return; // nothing written yet on this line
    Cell *row = ring_.view_row(cursor_.row.get());
    if (row[col].width == 0 && col > 0) --col; // step back over a wide spacer
    Cell &target = row[col];

    std::u32string seq{marks_of(target)};
    if (seq.size() >= kMaxClusterLen) return; // sanity cap: no unbounded growth per cell
    seq.push_back(cp);
    const std::uint16_t idx = intern_marks(seq);
    if (idx != 0) {
        target.marks = idx & 0x3FFFu;
        stamp(cursor_.row.get());
    }
}

void Screen::cursor_past_picture() {
    const auto &pl = graphics_.last_placed();
    if (!pl || !pl->move_cursor) return;
    wrap_pending_ = false;
    const std::int32_t col = cursor_.col.get();
    const int rows = std::clamp(pl->rows, 1, 4096);
    if (pl->sixel && !inert_modes_.contains(8452)) {
        // to the line below the picture, in the column it started at
        for (int i = 0; i < rows; ++i) line_feed();
        cursor_.col = Col{col};
    } else {
        // kitty (and iTerm2, and a sixel under mode 8452): right by its
        // columns, down by its rows less one (C=1 opts out); past the right
        // edge, the start of the next line
        for (int i = 0; i + 1 < rows; ++i) line_feed();
        const std::int32_t to = col + std::max(pl->cols, 0);
        if (to >= size_.cols && !pl->sixel) {
            cursor_.col = Col{0};
            line_feed();
        } else {
            cursor_.col = Col{std::min(to, size_.cols - 1)};
        }
    }
}

GfxContext Screen::gfx_context() const noexcept {
    GfxContext c;
    c.cursor_row = cursor_.row.get();
    c.cursor_col = cursor_.col.get();
    c.rows = size_.rows;
    c.cols = size_.cols;
    c.cell_w = std::max(cell_w_, 1);
    c.cell_h = std::max(cell_h_, 1);
    return c;
}

bool Screen::inline_image(std::string_view osc) {
    // OSC 1337 ; File=... | MultipartFile=... | FilePart=... | FileEnd
    bool placed = false;
    if (osc.starts_with("File=")) {
        placed = graphics_.handle_iterm_file(osc.substr(5), gfx_context());
    } else {
        const auto eq = osc.find('=');
        const std::string_view k = osc.substr(0, eq), v = eq == std::string_view::npos ? std::string_view{} : osc.substr(eq + 1);
        placed = graphics_.handle_iterm_part(k, v, gfx_context());
    }
    if (placed) {
        cursor_past_picture();
        touch();
    }
    return placed;
}

void Screen::scroll_pictures(std::int32_t amount, std::int32_t top, std::int32_t bottom) {
    if (graphics_.empty()) return;
    const bool margins = top != 0 || bottom != size_.rows - 1;
    const auto limit = on_alt_ ? 0 : -static_cast<std::int32_t>(std::min<std::size_t>(max_history_, 1u << 30));
    graphics_.scroll(amount, top, bottom, margins, limit, cell_w_, cell_h_);
}

// After a reflow: each picture goes where its line went.
void Screen::reflow_pictures(std::int64_t hist0) {
    if (graphics_.empty()) return;
    const auto hist1 = static_cast<std::int64_t>(log_.rows()) + static_cast<std::int64_t>(ring_.scrollback());
    graphics_.remap_rows([&](std::int32_t row) -> std::optional<std::int32_t> {
        const std::int64_t old_abs = hist0 + row;
        if (old_abs < 0) return std::nullopt;
        const std::int64_t n = remap_abs_after_resize(old_abs);
        if (n < 0) return std::nullopt;
        return static_cast<std::int32_t>(n - hist1);
    });
}

bool Screen::join_cluster(char32_t cp) {
    // The cluster is the last glyph written: the cell left of the cursor, or
    // under it while a wrap is pending; a wide glyph's spacer is stepped over.
    std::int32_t col = wrap_pending_ ? cursor_.col.get() : cursor_.col.get() - 1;
    if (col < 0 || col >= size_.cols) return false;
    const std::int32_t r = cursor_.row.get();
    Cell *row = ring_.view_row(r);
    if (row[col].width == 0 && col > 0) --col;
    Cell &target = row[col];
    if (target.width == 0) return false;
    const std::u32string_view have = marks_of(target);
    if (!grapheme::continues(target.cp, have, cp)) return false;
    // (a Prepend joining a Prepend: the cluster still takes what follows)
    if (cp >= 0x600 && grapheme::props(cp).gb == grapheme::Gb::Prepend) prepend_pending_ = true;
    if (have.size() >= kMaxClusterLen) return true;   // part of the cluster, past what a cell keeps
    std::u32string seq{have};
    seq.push_back(cp);
    const std::uint16_t idx = intern_marks(seq);
    if (idx == 0) return true;
    stamp(r);
    target.marks = idx & 0x3FFFu;
    const int was = target.width;
    const int now = grapheme::cluster_width(target.cp, seq);
    const std::int32_t right = right_bound();
    if (was == 1 && now == 2 && col + 1 <= right) {
        // VS16: the emoji's picture is two cells. Its second half becomes the
        // spacer (dissolving whatever wide pair was there), and the cursor
        // moves past it -- or waits at the margin to wrap.
        clean_wide_at(cursor_.row, col + 1);
        target.width = 2;
        row[col + 1] = Cell{U' ', target.pen, 0, 0, target.link};
        ring_.note_used(r, col + 2);
        ring_.mark_view_wide(r);
        if (col + 2 > right) {
            cursor_.col = Col{col + 1};   // on the glyph's second half, as put() leaves a wide one
            wrap_pending_ = true;
        } else {
            cursor_.col = Col{col + 2};
            wrap_pending_ = false;
        }
    } else if (was == 2 && now == 1) {
        // VS15: the text glyph, one cell; the spacer is a blank again and
        // the next character goes right after it.
        target.width = 1;
        if (col + 1 < size_.cols) row[col + 1] = Cell{U' ', target.pen, 1, 0, target.link};
        cursor_.col = Col{col + 1};
        wrap_pending_ = false;
    }
    touch();
    return true;
}

void Screen::put(char32_t cp) {
    // Fast path: the overwhelmingly common case is a single-width printable that
    // index() + ONE stamp(), skipping the general machinery below. This is the
    // hot loop under any flood, so it's worth the special-case.
    if (charset_g0_ == Charset::Ascii && !charset_use_g1_ && !wrap_pending_ && !insert_mode_ &&
        !prepend_pending_ && cp >= 0x20 && cp < 0x7f) {
        const std::int32_t col = cursor_.col.get();
        // ...over a plain narrow cell: half of a wide pair (a lead or its
        // spacer) goes through the general path, which dissolves the pair
        if (col < right_bound() && cell_ptr(cursor_.row, cursor_.col)->width == 1) {
            // Room to write and advance without wrapping.
            const std::int32_t r = cursor_.row.get();
            stamp(r);
            *cell_ptr(cursor_.row, cursor_.col) = Cell{cp, pen_, 1, 0, cur_link_};
            ring_.note_used(r, col + 1);
            last_char_ = cp;
            cursor_.col = Col{col + 1};
            ++generation_;
            return;
        }
        // At/over the right margin: fall through to the wrapping logic.
    }

    cp = map_charset(cp); // VT100 line-drawing charset, if active
    int w = char_width(cp);
    // A line one cell wide (a one-column pane) has room for a double-width
    // glyph nowhere, and wrapping can't make any: it takes the one cell, as
    // it does below when there's no room and no wrap. (It used to wrap to
    // the same column and write its spacer past the end of the row.)
    if (w == 2 && right_bound() <= left_bound()) w = 1;

    // Mode 2027: a codepoint that continues the last cluster (a mark, VS16,
    // a flag's second indicator, the next emoji of a ZWJ family, a skin
    // tone, a conjunct's consonant -- or anything after a Prepend) joins
    // its cell instead of taking cells of its own.
    const bool after_prepend = std::exchange(prepend_pending_, false);
    if (grapheme_clusters_ && (after_prepend || (cp >= 0x300 && grapheme::may_continue(cp))) && join_cluster(cp)) {
        last_char_ = char_width(cp) > 0 ? cp : 0;   // REP: what xterm would repeat (nothing, for a mark)
        return;
    }

    // A Prepend character (GB9b) STARTS a cluster even with no width of its
    // own (U+0600 ARABIC NUMBER SIGN, U+06DD END OF AYAH): it takes a cell,
    // and the base that follows joins it -- the cluster is then as wide as
    // that base (grapheme::cluster_width), so the row counts what wcwidth
    // counts for the pair.
    const bool prepend = grapheme_clusters_ && cp >= 0x600 && grapheme::props(cp).gb == grapheme::Gb::Prepend;
    if (prepend && w == 0) w = 1;

    // Combining / zero-width marks attach to the preceding cell rather than
    // advancing the cursor, so "e" + U+0301 stays one cluster the host can
    // render as é. Dropping them (as we used to) silently mangles any accented
    // text that arrives decomposed. (A zero-width codepoint UAX #29 starts a
    // cluster with -- a lone Hangul vowel or final jamo, a format character
    // -- has no cell to start: it joins the cell before it too, text kept.)
    if (w == 0) {
        last_char_ = 0;   // REP repeats nothing after a mark (xterm: its width is 0)
        attach_mark(cp);
        touch();
        return;
    }

    const bool had_lcf = wrap_pending_;
    if (wrap_pending_) {
        // The autowrap happens NOW, so this is when the row becomes a soft
        // wrap. Recording it when the last column was merely filled was
        // wrong: a CR, LF or cursor move cancels a pending wrap, and the row
        // was then hard-terminated but flagged wrapped. fish fills a row with
        // spaces after every command (its missing-newline marker) and then
        // CRs over it, so every prompt row was flagged and a resize rejoined
        // each prompt with the line below it (seen in hand as indented output
        // after splitting a pane).
        // The flag is DEC's Last Column Flag, set whether DECAWM is on or not
        // (xterm do_wrap): only WITH it does the glyph wrap; without it, it
        // overwrites the last column. (So turning DECAWM on after a full
        // line makes the next glyph wrap, as on xterm.)
        if (autowrap_) {
            set_wrapped(cursor_.row.get(), true);
            cursor_.col = Col{left_bound()};
            line_feed();
        }
        wrap_pending_ = false;
    }

    // Past the line's last column -- only a double-width line's half has
    // one, and DECDWL can leave the cursor beyond it (xterm repaint_line) --
    // a glyph wraps before it is written, as xterm's dotext does with no
    // column left; without autowrap it lands on that last column.
    if (cursor_.col.get() > right_bound()) [[unlikely]] {
        if (autowrap_) {
            set_wrapped(cursor_.row.get(), true);
            cursor_.col = Col{left_bound()};
            line_feed();
        } else {
            cursor_.col = Col{right_bound()};
        }
    }

    // A double-width glyph that won't fit before the right margin wraps to the
    // next line first (leaving the last column blank), as real terminals do.
    if (w == 2 && cursor_.col.get() + 1 > right_bound()) {
        if (autowrap_) {
            // Blank the final column, then wrap to the left margin. The row
            // MUST be marked soft-wrapped: it continues on the next line, and
            // without the flag reflow treated it as hard-terminated, so
            // rewrapping split the logical line and injected the unusable
            // padding column into the middle of it.
            // the cell blanked may be half of a wide pair (the cursor on a
            // spacer): the pair goes whole
            clean_wide_at(cursor_.row, cursor_.col.get());
            at(cursor_.row, cursor_.col) = Cell{};
            set_wrapped(cursor_.row.get(), true);
            cursor_.col = Col{left_bound()};
            line_feed();
        } else {
            // No room and no wrap. The last glyph wins the margin, as on
            // xterm (dotext, WRAPAROUND off): a wide glyph written right
            // after another one, in the same run of text, replaces it in its
            // two cells; after a narrow one, nothing, or a control between
            // (xterm handles each run of text as one), it is dropped -- what
            // is there keeps the last column.
            const std::int32_t c = cursor_.col.get();
            const Cell *row = ring_.view_row(cursor_.row.get());
            // the glyph written last: under the cursor if the Last Column
            // Flag was set (the cursor stays on it), else left of it
            std::int32_t prev = had_lcf ? c : c - 1;
            if (prev > 0 && row[prev].width == 0) --prev;           // a wide glyph's second half
            if (last_char_ == 0 || prev < left_bound() || row[prev].width != 2) {
                last_char_ = cp;   // (still the last character printed, for REP)
                touch();
                return;
            }
            cursor_.col = Col{prev};
        }
    }

    // Dissolve any wide pair the target cell(s) belong to before overwriting,
    // so a half-overwritten CJK/emoji never leaves an orphan (gap / stale glyph).
    // A wide write occupies two cells, so clean both.
    //
    // The spacer goes at col + 1, which must be on the line: whatever led
    // here (a wrap, margins, a resize), a wide glyph still without room is
    // one cell. This is what keeps the write below inside the row.
    if (w == 2 && cursor_.col.get() + 1 > right_bound()) w = 1;
    {
        const std::int32_t c0 = cursor_.col.get();
        // IRM: make room first, shifting the rest of the line (to the right
        // margin) right by the glyph's width; what falls off is lost.
        if (insert_mode_) insert_chars_at(cursor_.row.get(), c0, w);
        clean_wide_at(cursor_.row, c0);
        if (w == 2) clean_wide_at(cursor_.row, c0 + 1);
    }
    at(cursor_.row, cursor_.col) =
        Cell{cp, pen_, static_cast<std::uint16_t>(w & 3), 0, cur_link_};
    last_char_ = cp; // remember for REP (CSI Ps b)
    if (w == 2) {
        // The second half is a spacer the renderer skips. The base cell was just
        // written via at() (which stamped the row + bumped note_used to col+1);
        // write the spacer DIRECTLY through the row pointer and extend note_used
        // to col+2, avoiding a second at() (stamp + view_row) for the same row.
        const std::int32_t c0 = cursor_.col.get();
        cell_ptr(cursor_.row, Col{c0 + 1})[0] = Cell{U' ', pen_, 0, 0, cur_link_};
        ring_.note_used(cursor_.row.get(), c0 + 2);
        ring_.mark_view_wide(cursor_.row.get());   // the only writer of a width-2 cell
    }
    {
        // A spacer right after the glyph has no lead (the glyph, or its own
        // spacer, is left of it): an orphan, blanked -- as put_text does at
        // the end of a run, so a run and the same glyphs one by one agree.
        const std::int32_t after = cursor_.col.get() + w;
        if (after < size_.cols) {
            Cell *row = ring_.view_row(cursor_.row.get());
            if (row[after].width == 0) {
                row[after] = blank_cell();
                ring_.note_used(cursor_.row.get(), after + 1);
            }
        }
    }

    const int advance = w;
    if (cursor_.col.get() + advance > right_bound()) {
        // The row is full. The cursor goes to its last column -- for a wide
        // glyph, onto its second half, as xterm leaves it (and reports it:
        // CSI 6n) -- and it soft-wraps only if another glyph follows (see
        // the wrap_pending_ branch above, which records it).
        cursor_.col = Col{cursor_.col.get() + advance - 1};
        wrap_pending_ = true;   // the Last Column Flag (see the branch above)
    } else {
        cursor_.col += advance;
    }
    prepend_pending_ = prepend;   // what is printed next joins it
    touch();
}

void Screen::execute(std::uint8_t c0) {
    switch (c0) {
    case 0x08: backspace(); break;         // BS
    case 0x09: tab(); break;               // HT
    case 0x0A:                              // LF
    case 0x0B:                              // VT
    case 0x0C:                              // FF: all three index (xterm CASE_VMOT)
        line_feed();
        if (newline_mode_) carriage_return(); // LNM: LF also returns
        break;
    case 0x0D: carriage_return(); break;   // CR
    case 0x0E: charset_use_g1_ = true; break;  // SO — invoke G1
    case 0x0F: charset_use_g1_ = false; break; // SI — invoke G0
    case 0x07: // BEL
        if (pending_) pending_->emplace_back(RingBell{});
        break;
    default: break;
    }
}

// DEC Special Graphics: ASCII 0x5F..0x7E map to line-drawing / block glyphs.
// This is the classic VT100 alternate charset every ncurses TUI uses for
// borders when it isn't emitting UTF-8. Indexed by (cp - 0x5F).
char32_t Screen::map_charset(char32_t cp) const noexcept {
    const Charset cs = charset_use_g1_ ? charset_g1_ : charset_g0_;
    if (cs != Charset::DecGraphics || cp < 0x5F || cp > 0x7E) return cp;
    static constexpr char32_t kDec[] = {
        // 0x5F ' '        0x60 ◆        0x61 ▒        0x62 ␉(HT)   0x63 ␌(FF)
        0x00A0,          0x25C6,        0x2592,        0x2409,        0x240C,
        // 0x64 ␍(CR)   0x65 ␊(LF)   0x66 °        0x67 ±        0x68 ␤(NL)
        0x240D,          0x240A,        0x00B0,        0x00B1,        0x2424,
        // 0x69 ␋(VT)   0x6A ┘        0x6B ┐        0x6C ┌        0x6D └
        0x240B,          0x2518,        0x2510,        0x250C,        0x2514,
        // 0x6E ┼        0x6F ⎺        0x70 ⎻        0x71 ─        0x72 ⎼
        0x253C,          0x23BA,        0x23BB,        0x2500,        0x23BC,
        // 0x73 ⎽        0x74 ├        0x75 ┤        0x76 ┴        0x77 ┬
        0x23BD,          0x251C,        0x2524,        0x2534,        0x252C,
        // 0x78 │        0x79 ≤        0x7A ≥        0x7B π        0x7C ≠
        0x2502,          0x2264,        0x2265,        0x03C0,        0x2260,
        // 0x7D £        0x7E ·
        0x00A3,          0x00B7,
    };
    return kDec[cp - 0x5F];
}

// OSC 8 open/close. `params` is the (possibly empty) id= section, `uri` the
// target. An empty uri closes the current link. We intern each URI into links_
// and stamp cur_link_ onto subsequent put()s. To keep hovering a whole link
// working, a repeated open with the same key/uri reuses the same id.
void Screen::set_hyperlink(std::string_view params, std::string_view uri) {
    if (uri.empty()) {
        cur_link_ = 0;
        cur_link_key_.clear();
        return;
    }
    // Reuse the current id if the same link is re-opened (id= param or exact
    // URI match), so a link split across writes stays one clickable region.
    if (cur_link_ != 0 &&
        ((!params.empty() && params == cur_link_key_) ||
         (cur_link_ - 1u < links_.size() && links_[cur_link_ - 1u] == uri))) {
        return;
    }
    if (links_.size() >= 0xFFFE) {
        links_.clear(); // pathological: reset the table rather than overflow u16
    }
    links_.emplace_back(uri);
    cur_link_ = static_cast<std::uint16_t>(links_.size()); // id = index+1
    cur_link_key_.assign(params);
}

std::string_view Screen::link_at(std::int32_t vrow, std::int32_t col) const noexcept {
    if (vrow < 0 || vrow >= size_.rows || col < 0 || col >= size_.cols) return {};
    const auto cells = row(Row{vrow});
    const std::uint16_t id = cells[static_cast<std::size_t>(col)].link;
    if (id != 0 && id - 1u < links_.size()) return links_[id - 1u];
    // No explicit OSC 8 link: fall back to auto-detecting a bare URL under the
    // cursor by scanning the row's text. The result is cached in detected_url_
    // so the returned view stays valid until the next link_at call.
    return detect_url_at(vrow, col);
}

namespace {
// A codepoint that can appear in a URL body (RFC 3986 unreserved + sub-delims +
// path/query punctuation). Deliberately excludes whitespace and a few trailing
// punctuation chars handled separately.
bool url_body_cp(char32_t c) {
    if ((c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z') || (c >= U'0' && c <= U'9'))
        return true;
    switch (c) {
    case U'-': case U'.': case U'_': case U'~': case U':': case U'/': case U'?':
    case U'#': case U'[': case U']': case U'@': case U'!': case U'$': case U'&':
    case U'\'': case U'(': case U')': case U'*': case U'+': case U',': case U';':
    case U'=': case U'%': case U'|':
        return true;
    default:
        return false;
    }
}
} // namespace

std::string_view Screen::detect_url_at(std::int32_t vrow, std::int32_t col) const noexcept {
    const auto cells = row(Row{vrow});
    if (!url_body_cp(cells[static_cast<std::size_t>(col)].cp)) return {};
    // Expand to the maximal URL-char run on this row.
    std::int32_t lo = col, hi = col;
    while (lo > 0 && url_body_cp(cells[static_cast<std::size_t>(lo - 1)].cp)) --lo;
    while (hi + 1 < size_.cols && url_body_cp(cells[static_cast<std::size_t>(hi + 1)].cp)) ++hi;

    // Build the run text.
    std::string run;
    run.reserve(static_cast<std::size_t>(hi - lo + 1));
    for (std::int32_t c = lo; c <= hi; ++c) {
        const char32_t cp = cells[static_cast<std::size_t>(c)].cp;
        if (cp == 0) break;
        // Encode back to UTF-8 (URLs are ASCII in practice, but be safe).
        if (cp < 0x80) run.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            run.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            run.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            run.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            run.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            run.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    // Require a known scheme prefix; find it within the run and clip to it (the
    // run may start before the scheme if surrounded by url_body punctuation).
    static constexpr std::string_view schemes[] = {"https://", "http://", "ftp://",
                                                    "file://", "mailto:"};
    std::size_t best = std::string::npos;
    for (auto sv : schemes) {
        const std::size_t p = run.find(sv);
        if (p != std::string::npos && p < best) best = p;
    }
    if (best == std::string::npos) return {};
    std::string_view url{run};
    url.remove_prefix(best);
    // Trim trailing punctuation that's usually sentence/markup, not URL.
    while (!url.empty()) {
        const char b = url.back();
        if (b == '.' || b == ',' || b == ';' || b == ':' || b == ')' || b == ']' ||
            b == '\'' || b == '!' || b == '?')
            url.remove_suffix(1);
        else
            break;
    }
    if (url.size() < 8) return {}; // shorter than "http://x" isn't worth it
    detected_url_.assign(url);
    return detected_url_;
}

bool Screen::set_hover(std::int32_t vrow, std::int32_t col) noexcept {
    std::uint16_t id = 0;
    if (vrow >= 0 && vrow < size_.rows && col >= 0 && col < size_.cols) {
        id = row(Row{vrow})[static_cast<std::size_t>(col)].link;
    }
    if (id == hover_link_) return false;
    hover_link_ = id;
    touch(); // the hovered link's underline appears/moves — needs a redraw
    return true;
}

// IND / LF / VT / FF (xterm xtermIndex): down one row, scrolling the region
// only when the cursor is ON its bottom margin AND inside the left/right
// margins. Below the region, or outside the column margins, it's a plain
// cursor-down that stops at the screen edge.
void Screen::line_feed() {
    wrap_pending_ = false;
    const std::int32_t r = cursor_.row.get();
    const bool col_inside = !lr_margins_ || (cursor_.col.get() >= scroll_left_ && cursor_.col.get() <= scroll_right_);
    if (r == scroll_bottom_ && col_inside) {
        scroll_up(1);
    } else if (r + 1 < size_.rows && r != scroll_bottom_) {
        ++cursor_.row;
    }
    touch();
}

// RI (xterm RevIndex): the mirror of line_feed.
void Screen::reverse_index() {
    wrap_pending_ = false;
    const std::int32_t r = cursor_.row.get();
    const bool col_inside = !lr_margins_ || (cursor_.col.get() >= scroll_left_ && cursor_.col.get() <= scroll_right_);
    if (r == scroll_top_ && col_inside) {
        scroll_down(1);
    } else if (r > 0 && r != scroll_top_) {
        --cursor_.row;
    }
    touch();
}

void Screen::carriage_return() {
    wrap_pending_ = false;
    // To the left margin when at/right of it (always, in origin mode), else
    // column 0: a cursor addressed outside the margins isn't pulled in.
    const std::int32_t left = margin_left();
    cursor_.col = Col{(origin_mode_ || cursor_.col.get() >= left) ? left : 0};
    touch();
}

// BS / CUB (xterm CursorBack), including both reverse-wrap modes:
//   ?45   with ?7: back over the left margin onto the previous row IF it
//         soft-wrapped into this one (the logical line), stopping otherwise.
//   ?1045 with ?7: wrap to the previous row unconditionally, and from the top
//         margin to the bottom margin.
// With a pending wrap (cursor past the last column), the first step only
// cancels the pending wrap.
void Screen::cursor_back(std::int32_t n) {
    const bool rev = reverse_wrap_ && autowrap_;
    const bool rev2 = reverse_wrap_ext_ && autowrap_;
    std::int32_t left = margin_left();
    const std::int32_t right = margin_right();
    const std::int32_t top = scroll_top_, bottom = scroll_bottom_;
    std::int32_t col = cursor_.col.get(), row = cursor_.row.get();
    if (col < left) left = 0; // already outside the margin: let it go

    std::int32_t count = n;
    if (count > 0) {
        if ((rev || rev2) && wrap_pending_) --count;
        else --col;
    }
    bool fetched = true; // `row` is the cursor's own row
    for (;;) {
        if (col < left) {
            if (rev2) {
                col = right;
                if (row == top) row = bottom + 1;
            } else if (!rev) {
                col = left;
                break;
            }
            fetched = false;
            --row;
        }
        if (!fetched) {
            fetched = true;
            if (row < 0) { row = 0; col = left; break; }
            if (row != cursor_.row.get()) {
                if (!rev2 && !ring_.view_wrapped(row)) {
                    if (row < bottom) ++row; // reverse-wrap failed
                    col = left;
                    break;
                }
                col = right;
            }
        }
        if (--count <= 0) break;
        --col;
    }
    cursor_.row = Row{std::clamp(row, 0, size_.rows - 1)};
    cursor_.col = Col{std::clamp(col, 0, size_.cols - 1)};
    wrap_pending_ = false;
    touch();
}

void Screen::backspace() { cursor_back(1); }

// HT (xterm TabToNextStop): next stop, never past the right margin when
// DECLRMM is on, else the last column.
void Screen::tab() {
    // xterm TabNext: with the curses "more" fix (?41), a TAB in the
    // pending-wrap state wraps first, then tabs on the new line.
    if (curses_more_ && wrap_pending_ && autowrap_) {
        line_feed();
        cursor_.col = Col{0};
        wrap_pending_ = false;
    }
    std::int32_t next = next_tab_stop(cursor_.col.get());
    // xterm TabToNextStop: the bound is the right margin under DECLRMM, else
    // the line's last column (half the line, double width) -- and the
    // cursor goes to it even from past it (a TAB never leaves it beyond).
    const std::int32_t max = lr_margins_ ? scroll_right_ : line_last_col(cursor_.row.get());
    if (next > max) next = max;
    cursor_.col = Col{next};
    touch();
}

std::int32_t Screen::next_tab_stop(std::int32_t col) const noexcept {
    for (std::int32_t c = col + 1; c < size_.cols; ++c) {
        if (c < static_cast<std::int32_t>(tab_stops_.size()) && tab_stops_[static_cast<std::size_t>(c)]) {
            return c;
        }
    }
    return size_.cols - 1;
}

std::int32_t Screen::prev_tab_stop(std::int32_t col) const noexcept {
    for (std::int32_t c = col - 1; c > 0; --c) {
        if (c < static_cast<std::int32_t>(tab_stops_.size()) && tab_stops_[static_cast<std::size_t>(c)]) {
            return c;
        }
    }
    return 0;
}

void Screen::set_tab_stop() {
    const std::int32_t c = cursor_.col.get();
    if (c >= 0 && c < static_cast<std::int32_t>(tab_stops_.size())) {
        tab_stops_[static_cast<std::size_t>(c)] = true;
    }
}

void Screen::clear_tab_stop(int mode) {
    if (mode == 3) {
        std::fill(tab_stops_.begin(), tab_stops_.end(), false);
    } else { // mode 0: clear the stop at the cursor column
        const std::int32_t c = cursor_.col.get();
        if (c >= 0 && c < static_cast<std::int32_t>(tab_stops_.size())) {
            tab_stops_[static_cast<std::size_t>(c)] = false;
        }
    }
}

// Scroll the region [scroll_top_, scroll_bottom_] up by n rows. Rows leaving
// the top of a FULL-SCREEN region (top==0) are pushed to scrollback history;
// within a restricted region they're simply discarded (VTE/xterm semantics).
// Scroll the region up by n rows (SU / index at bottom). Rows that leave the
// TOP of a full-screen scroll go into the scrollback (primary buffer only).
void Screen::scroll_up(std::int32_t n) {
    const std::int32_t region = scroll_bottom_ - scroll_top_ + 1;
    n = std::clamp(n, 0, region);
    if (n == 0) return;

    // Left/right margins active: scroll only the columns [left, right] within
    // the region, cell by cell. No scrollback in this mode (DEC semantics).
    if (lr_margins_ && (scroll_left_ > 0 || scroll_right_ < size_.cols - 1)) {
        const std::int32_t l = scroll_left_, r = scroll_right_;
        for (std::int32_t row = scroll_top_; row <= scroll_bottom_ - n; ++row)
            for (std::int32_t c = l; c <= r; ++c)
                copy_cell(row, c, row + n, c);
        for (std::int32_t row = scroll_bottom_ - n + 1; row <= scroll_bottom_; ++row)
            for (std::int32_t c = l; c <= r; ++c) at(Row{row}, Col{c}) = blank_cell();
        heal_edges(scroll_top_, scroll_bottom_, l, r);
        stamp_range(scroll_top_, scroll_bottom_);
        touch();
        return;
    }

    scroll_pictures(-n, scroll_top_, scroll_bottom_);   // pictures ride with the text
    const bool full_screen = (scroll_top_ == 0 && scroll_bottom_ == size_.rows - 1);
    // Every major terminal saves the lines scrolled off a region whose TOP
    // margin is the first row, as it does for a full-screen scroll: xterm
    // (xtermScroll, top_marg == 0), kitty (margin_top == 0), Alacritty
    // ("only rotate history if the region starts at the top"), VTE, Ghostty,
    // WezTerm, foot. It's how a status line pinned below a region keeps the
    // scrollback above it intact. Done as the zero-copy full-screen scroll,
    // then the rows below the region are put back where they were.
    const bool top_anchored = scroll_top_ == 0 && scroll_bottom_ < size_.rows - 1 && !on_alt_;

    if (full_screen || top_anchored) {
        // THE zero-copy path. Each scrolled line's storage stays put in the
        // ring: the top visible row simply becomes the newest scrollback line
        // (primary buffer), or is recycled (alt screen), and the view slides
        // down by one — no row is copied. Only the new bottom row is blanked.
        const Cell blank = blank_cell();
        const bool keep = !on_alt_;
        if (keep && history_epoch() != push_epoch_) ++rewrites_;   // history changed since the last push
        for (std::int32_t i = 0; i < n; ++i) {
            // The cap spans BOTH parts of history. The ring is sized for the
            // whole cap, so while the log still holds rows, a pushed row
            // evicts the log's oldest one; once the log is empty the ring's
            // own recycling takes over, exactly as before.
            // A full ring with history to keep: the older half of its
            // history moves to the log rather than being recycled (before
            // the cap below, which then finds those rows in the log) -- or,
            // narrow output, the ring grows to hold the whole cap. A ring
            // that holds it recycles its own oldest row (the log is empty).
            if (keep && spill_ && ring_.total() == ring_.cap_slots() && ring_.scrollback() > 0) {
                if (ring_spare() < max_history_) {
                    const std::size_t k = ring_.scrollback() - ring_spare() / 2;
                    if (adapt_ && narrow_history(k)) grow_ring();
                    else spill_history(k);
                } else if (grown_) {
                    note_recycled();
                }
            }
            if (keep && log_.rows() > 0 && hist_rows() >= max_history_) log_.evict_rows(1);
            ring_.scroll_up_one(keep, blank);
            if (keep) ++pushed_rows_;
        }
        if (keep) push_epoch_ = history_epoch();
        // If the user is scrolled up reading history, KEEP THEIR VIEW ANCHORED
        // to the same content: each line pushed into scrollback would otherwise
        // slide what they're reading up by one row. Bump scroll_offset_ by the
        // rows added to history (clamped to the cap) so the viewport stays put
        // instead of creeping. At the live bottom (offset 0) we do nothing, so
        // normal output still follows the tail.
        if (keep && scroll_offset_ > 0) {
            scroll_offset_ = std::min(scroll_offset_ + n,
                                      static_cast<std::int32_t>(hist_rows()));
        }
        // Wrapped flags and line attributes travel with the row storage
        // inside the ring (the rows below a top-anchored region are put back
        // whole, attributes included, by copy_view_row below).
        if (top_anchored) {
            // The full-screen scroll moved the rows below the region up by n
            // and opened blanks at the very bottom. Put the tail back: each
            // of its rows down by n (bottom first: a row is read before
            // anything lands on it), then blank the n rows that open at the
            // region's bottom. A copy and a blank a row -- not a rotation
            // through a scratch row, three copies a row, on every line of a
            // flood under zero's bar (45% of its mirror's time).
            const std::int32_t tail = size_.rows - 1 - scroll_bottom_;
            for (std::int32_t t = tail - 1; t >= 0; --t) ring_.copy_view_row(scroll_bottom_ + 1 + t, scroll_bottom_ - n + 1 + t);
            for (std::int32_t r = scroll_bottom_ - n + 1; r <= scroll_bottom_; ++r) ring_.blank_view_row(r, blank);
        }
        // Each row's token goes up with it (only the opened rows are new);
        // rows below a top-anchored region were put back as they were: not
        // changed (zero's bar lives there -- stamping it redrew the bar after
        // every line of a flood, 600 bytes a frame).
        slide_stamps(0, scroll_bottom_, n);
        touch();
        return;
    }

    // Restricted vertical region (top/bottom margins), or any region on the
    // alternate screen: no scrollback (DEC: only a full-screen scroll feeds
    // it). The rows rotate in place (RowRing::rotate_region: their ring
    // offsets, no cell copied) and the n that come round to the bottom are
    // blanked -- each its used prefix only (BCE marks it full). Every line of
    // `yes` in a tmux pane or under a status bar takes this path.
    const Cell blank = blank_cell();
    ring_.rotate_view_up(scroll_top_, scroll_bottom_, n);
    for (std::int32_t row = scroll_bottom_ - n + 1; row <= scroll_bottom_; ++row) ring_.blank_view_row(row, blank);
    slide_stamps(scroll_top_, scroll_bottom_, n);
    touch();
}

// The oldest `k` ring history rows become log lines: soft-wrapped rows join,
// the first continues the log's open line. Each row gives the cells that
// paint it back: a hard row up to its last cell that isn't exactly Cell{}
// (what painting pads with -- a linked or coloured space is kept), a soft
// row all of it. A wide lead with no spacer after it (the screen can leave
// one in the last column) stays one cell: the log lays it out so
// (LineLog::take_at), and a resize's re-cut gives it the spacer the grid
// reflow would. So nothing a host reads changes: the same rows, at the same
// absolute numbers, the same cells.
// (Not blank(): that ignores links, and a reflow is free to drop them, a
// spill isn't.) A soft row followed by an empty one ends its line there:
// joined, the two would be one row.
void Screen::spill_history(std::size_t k) {
    ring_.normalize();
    k = std::min(k, ring_.scrollback());
    if (k == 0 || on_alt_) return;
    const std::int32_t cols = size_.cols;
    if (log_.width() != cols) log_.set_width(cols);
    const Cell none{};
    const bool fill_blank = ring_.fill_is_blank();
    std::vector<Cell> &line = spill_cells_;
    line.clear();
    bool cont = log_.open();   // the first row continues the log's open line
    bool wide = false;
    const auto emit = [&](bool open) {
        const auto n = static_cast<std::uint32_t>(line.size());
        if (cont) log_.extend_open(line.data(), n, open);
        else (void)log_.push_owned(line.data(), n, open, wide);
        cont = false;
        wide = false;
        line.clear();
    };
    // A row's content length, as above.
    const auto cut = [&](std::size_t i, bool soft) -> std::int32_t {
        const Cell *rowp = ring_.abs_row(i);
        std::int32_t len = cols;
        if (soft) {
            // All of it, the padding a wide glyph that didn't fit left too:
            // it lays out the same (a full row), a resize's re-cut drops it as
            // the grid reflow would -- and whether it IS padding depends on
            // the next row, which may still be live (and change).
            return len;
        }
        if (fill_blank) len = static_cast<std::int32_t>(ring_.used_abs(i));
        while (len > 0 && rowp[len - 1] == none) --len;
        return len;
    };
    bool soft = false;
    std::int32_t len = cut(0, ring_.wrapped_abs(0));
    // A line can't end in an empty row: an empty row continuing a soft one
    // keeps one cell (a Cell{}, which paints as the padding it is).
    if (cont && len == 0) len = 1;
    // The open line's last row may be short of the width (a wide glyph
    // wrapped off it, at a resize): what painted there is padding, Cell{}s
    // -- made real, so the rows appended start on a row of their own.
    if (cont) {
        const std::uint32_t have = log_.last_row_len();
        if (have < static_cast<std::uint32_t>(cols)) line.assign(static_cast<std::size_t>(cols) - have, none);
    }
    for (std::size_t i = 0; i < k; ++i) {
        soft = ring_.wrapped_abs(i);
        const Cell *rowp = ring_.abs_row(i);
        if (!soft && !cont && line.empty()) {   // a line of one row (most): straight from the ring
            (void)log_.push_owned(rowp, static_cast<std::uint32_t>(len), false, ring_.wide_abs(i));
        } else {
            line.insert(line.end(), rowp, rowp + len);
            wide = wide || ring_.wide_abs(i);
            if (!soft) emit(false);
        }
        // (the next row is always there: history rows sit above the screen's)
        std::int32_t next = cut(i + 1, ring_.wrapped_abs(i + 1));
        if (soft && next == 0) next = 1;
        len = next;
    }
    if (!line.empty() || cont) emit(true);
    ring_.drop_oldest(k);
}

// Narrow output -- a few cells a row -- costs the ring little: a recycled
// row clears its written prefix, a few cells, where the log pays for every
// line it takes and every one it evicts. So when the oldest `k` history rows
// (the batch about to spill) average at most kNarrowCells, the ring grows to
// hold the whole cap and recycles instead -- if that fits kGrowBytes (a cap
// of 10,000 rows 200 cells wide does). It shrinks back, spilling, once half
// the rows it recycles over a cap's worth of output (at most 8192) are wide.
// Storage only: what a host reads is the same either way.
namespace {
constexpr std::size_t kGrowBytes = std::size_t{64} << 20;
}

bool Screen::narrow_history(std::size_t k) const noexcept {
    if (!ring_.fill_is_blank() || k == 0) return false;
    const std::size_t cells = (static_cast<std::size_t>(size_.rows) + max_history_) * static_cast<std::size_t>(size_.cols);
    if (cells > kGrowBytes / sizeof(Cell)) return false;
    std::size_t sum = 0;
    for (std::size_t i = 0; i < k; ++i) sum += ring_.used_abs(i);
    return sum <= k * kNarrowCells;
}

void Screen::grow_ring() {
    grown_ = true;
    recycled_ = recycled_wide_ = 0;
    ring_.resize_keep(size_.rows, size_.cols, ring_spare(), ring_.fill_cell());
}

void Screen::note_recycled() {
    ++recycled_;
    if (ring_.used_abs(0) >= kWideCells) ++recycled_wide_;   // the row about to be recycled
    const auto window = static_cast<std::uint32_t>(std::clamp<std::size_t>(max_history_, 256, 8192));
    if (recycled_ < window) return;
    if (recycled_wide_ * 2 >= recycled_) {
        grown_ = false;
        spill_history(ring_.scrollback() - std::min(ring_.scrollback(), ring_spare() / 2));
        ring_.resize_keep(size_.rows, size_.cols, ring_spare(), ring_.fill_cell());
    }
    recycled_ = recycled_wide_ = 0;
}

// Scroll the region down by n rows (reverse index / SD); blanks the top.
void Screen::scroll_down(std::int32_t n) {
    const std::int32_t region = scroll_bottom_ - scroll_top_ + 1;
    n = std::clamp(n, 0, region);
    if (n == 0) return;

    // Column-restricted scroll when left/right margins are active.
    if (lr_margins_ && (scroll_left_ > 0 || scroll_right_ < size_.cols - 1)) {
        const std::int32_t l = scroll_left_, r = scroll_right_;
        for (std::int32_t row = scroll_bottom_; row >= scroll_top_ + n; --row)
            for (std::int32_t c = l; c <= r; ++c)
                copy_cell(row, c, row - n, c);
        for (std::int32_t row = scroll_top_; row < scroll_top_ + n; ++row)
            for (std::int32_t c = l; c <= r; ++c) at(Row{row}, Col{c}) = blank_cell();
        heal_edges(scroll_top_, scroll_bottom_, l, r);
        stamp_range(scroll_top_, scroll_bottom_);
        touch();
        return;
    }

    // Rotate the region the other way: bottom n rows wrap to the top, top n
    // rows are blanked.
    scroll_pictures(n, scroll_top_, scroll_bottom_);
    ring_.rotate_view_down(scroll_top_, scroll_bottom_, n);
    for (std::int32_t r = scroll_top_; r < scroll_top_ + n; ++r)
        ring_.blank_view_row(r, blank_cell());
    slide_stamps(scroll_top_, scroll_bottom_, -n);
    touch();
}

void Screen::insert_lines(std::int32_t n) {
    // IL only acts inside the scroll region and only when the cursor is within.
    if (cursor_.row.get() < scroll_top_ || cursor_.row.get() > scroll_bottom_) return;
    // xterm InsertLine/DeleteLine: only with the cursor inside the column margins.
    if (!col_in_margins(cursor_.col.get())) return;
    n = std::clamp(n, 0, scroll_bottom_ - cursor_.row.get() + 1);
    if (n == 0) return;
    const std::int32_t top = cursor_.row.get();
    // With left/right margins active, IL shifts ONLY the margin columns — the
    // cells outside them must not move. Rotating whole rows (the fast path
    // below) would drag the untouched columns along with them.
    if (lr_margins_ && (scroll_left_ > 0 || scroll_right_ < size_.cols - 1)) {
        const std::int32_t l = scroll_left_, r = scroll_right_;
        for (std::int32_t row = scroll_bottom_; row >= top + n; --row)
            for (std::int32_t c = l; c <= r; ++c)
                copy_cell(row, c, row - n, c);
        for (std::int32_t row = top; row < top + n && row <= scroll_bottom_; ++row)
            for (std::int32_t c = l; c <= r; ++c) at(Row{row}, Col{c}) = blank_cell();
        heal_edges(top, scroll_bottom_, l, r);
        cursor_.col = Col{l};
        wrap_pending_ = false;
        stamp_range(top, scroll_bottom_);
        touch();
        return;
    }
    // Rows [cursor, bottom-n] shift DOWN by n; the freshly-vacated top n rows
    // of the [cursor,bottom] sub-region are blanked.
    ring_.rotate_view_down(top, scroll_bottom_, n);
    for (std::int32_t r = top; r < top + n; ++r)
        ring_.blank_view_row(r, blank_cell());
    cursor_.col = Col{margin_left()};
    wrap_pending_ = false;   // xterm InsertLine: ResetWrap
    stamp_range(top, scroll_bottom_);
    touch();
}

std::int32_t Screen::collapse_blank_rows(std::int64_t from, std::int64_t to) {
    const auto base = static_cast<std::int64_t>(hist_rows());
    if (on_alt_ || to <= from || from < base) return 0;
    const auto r0 = static_cast<std::int32_t>(from - base), r1 = static_cast<std::int32_t>(to - base);
    if (r1 > cursor_.row.get()) return 0;
    for (std::int32_t r = r0; r < r1; ++r) {
        const Cell *row = ring_.view_row(r);
        for (std::int32_t c = 0; c < size_.cols; ++c)
            if (!row[c].blank()) return 0;
    }
    const Pos saved = cursor_;
    const bool saved_wrap = wrap_pending_;
    const std::int32_t top = scroll_top_, bottom = scroll_bottom_;
    const bool lr = lr_margins_;
    scroll_top_ = 0; scroll_bottom_ = size_.rows - 1; lr_margins_ = false;
    cursor_.row = Row{r0};
    delete_lines(r1 - r0);
    scroll_top_ = top; scroll_bottom_ = bottom; lr_margins_ = lr;
    cursor_ = saved;
    wrap_pending_ = saved_wrap;   // a host's tidy-up, not the program's DL
    cursor_.row = Row{saved.row.get() - (r1 - r0)};
    return r1 - r0;
}

void Screen::delete_lines(std::int32_t n) {
    if (cursor_.row.get() < scroll_top_ || cursor_.row.get() > scroll_bottom_) return;
    // xterm InsertLine/DeleteLine: only with the cursor inside the column margins.
    if (!col_in_margins(cursor_.col.get())) return;
    n = std::clamp(n, 0, scroll_bottom_ - cursor_.row.get() + 1);
    if (n == 0) return;
    const std::int32_t top = cursor_.row.get();
    // Same margin rule as IL: only the margin columns shift.
    if (lr_margins_ && (scroll_left_ > 0 || scroll_right_ < size_.cols - 1)) {
        const std::int32_t l = scroll_left_, r = scroll_right_;
        for (std::int32_t row = top; row <= scroll_bottom_ - n; ++row)
            for (std::int32_t c = l; c <= r; ++c)
                copy_cell(row, c, row + n, c);
        for (std::int32_t row = scroll_bottom_ - n + 1; row <= scroll_bottom_; ++row)
            for (std::int32_t c = l; c <= r; ++c) at(Row{row}, Col{c}) = blank_cell();
        heal_edges(top, scroll_bottom_, l, r);
        cursor_.col = Col{l};
        wrap_pending_ = false;
        stamp_range(top, scroll_bottom_);
        touch();
        return;
    }
    // Rows [cursor+n, bottom] shift UP by n; the vacated bottom n rows blank.
    ring_.rotate_view_up(top, scroll_bottom_, n);
    for (std::int32_t r = scroll_bottom_ - n + 1; r <= scroll_bottom_; ++r)
        ring_.blank_view_row(r, blank_cell());
    cursor_.col = Col{margin_left()};
    wrap_pending_ = false;   // xterm DeleteLine: ResetWrap
    stamp_range(top, scroll_bottom_);
    touch();
}

void Screen::insert_chars(std::int32_t n) { insert_chars_at(cursor_.row.get(), cursor_.col.get(), n); wrap_pending_ = false; }
void Screen::delete_chars(std::int32_t n) { delete_chars_at(cursor_.row.get(), cursor_.col.get(), n); wrap_pending_ = false; }

// ICH on row `r` at column `start` (xterm ScrnInsertChar): shifts the cells
// right within the right margin, blanking the gap. No-op outside the margins.
void Screen::insert_chars_at(std::int32_t r, std::int32_t start, std::int32_t n) {
    const std::int32_t right = margin_right();
    if (start < margin_left() || start > right) return; // outside the region
    n = std::clamp(n, 0, right + 1 - start);
    if (n == 0) return;
    stamp(r);
    for (std::int32_t c = right; c >= start + n; --c) copy_cell(r, c, r, c - n);
    for (std::int32_t c = start; c < start + n; ++c) at(Row{r}, Col{c}) = blank_cell();
    // A wide glyph shifted onto the margin's last column left its second
    // half past it: it can't be drawn whole, so it goes (xterm
    // ScrnInsertChar); heal_wide would keep it there as a legal lone lead.
    if (Cell *row = ring_.view_row(r); row[right].width == 2) row[right] = blank_cell();
    heal_wide(r, start - 1, right + 2);
    touch();
}

void Screen::delete_chars_at(std::int32_t r, std::int32_t start, std::int32_t n) {
    const std::int32_t right = margin_right();
    if (start < margin_left() || start > right) return;
    n = std::clamp(n, 0, right + 1 - start);
    if (n == 0) return;
    stamp(r);
    for (std::int32_t c = start; c <= right - n; ++c) copy_cell(r, c, r, c + n);
    for (std::int32_t c = right - n + 1; c <= right; ++c) at(Row{r}, Col{c}) = blank_cell();
    heal_wide(r, start - 1, right + 2);
    touch();
}

// After cells moved along row `r` (ICH, DCH): a wide glyph the move split --
// a lead whose spacer isn't next to it, a spacer whose lead isn't -- is
// blanked, so no half glyph is left (a lead in the last column, with no room
// for its spacer, is the one legal lone lead).
void Screen::heal_wide(std::int32_t r, std::int32_t c0, std::int32_t c1) noexcept {
    c0 = std::max(c0, 0);
    c1 = std::min(c1, size_.cols);
    Cell *row = ring_.view_row(r);
    for (std::int32_t c = c0; c < c1; ++c) {
        const bool lone_spacer = row[c].width == 0 && (c == 0 || row[c - 1].width != 2);
        const bool lone_lead = row[c].width == 2 && c + 1 < size_.cols && row[c + 1].width != 0;
        if (lone_spacer || lone_lead) {
            row[c] = blank_cell();
            ring_.note_used(r, c + 1);
        }
    }
}

// After the columns [l, r] of rows [top, bottom] moved or were erased on
// their own (a margin-confined scroll, IL/DL, a rectangle): a wide glyph
// straddling either edge had one half moved and the other not -- both go.
void Screen::heal_edges(std::int32_t top, std::int32_t bottom, std::int32_t l, std::int32_t r) noexcept {
    for (std::int32_t row = std::max(top, 0); row <= bottom && row < size_.rows; ++row) {
        heal_wide(row, l - 1, l + 1);
        heal_wide(row, r, r + 2);
    }
}

// xterm xtermColScroll: ICH (or DCH, `to_left`) of `n` columns at `at_col`
// on every row of the scroll region, if the cursor is inside the margin box.
// DECIC/DECDC use the cursor column; DECBI/DECFI the left margin.
void Screen::column_scroll(std::int32_t n, bool to_left, std::int32_t at_col) {
    if (n <= 0) return;
    const std::int32_t row = cursor_.row.get(), col = cursor_.col.get();
    if (row < scroll_top_ || row > scroll_bottom_ || col < margin_left() || col > margin_right()) return;
    for (std::int32_t r = scroll_top_; r <= scroll_bottom_; ++r) {
        if (to_left) delete_chars_at(r, at_col, n);
        else insert_chars_at(r, at_col, n);
    }
}
void Screen::column_scroll(std::int32_t n, bool to_left) { column_scroll(n, to_left, margin_left()); }

bool Screen::col_in_margins(std::int32_t c) const noexcept { return c >= margin_left() && c <= margin_right(); }

// ECH (xterm do_erase_char): ignores the margins; honours ISO protection.
void Screen::erase_chars(std::int32_t n) {
    const std::int32_t start = cursor_.col.get();
    n = std::clamp(n, 1, size_.cols - start);
    erase_span(cursor_.row.get(), start, start + n, erase_guard(false));
    wrap_pending_ = false;
    touch();
}

void Screen::cursor_tab(std::int32_t n) {
    for (std::int32_t i = 0; i < n; ++i) tab();
}

void Screen::cursor_back_tab(std::int32_t n) {
    for (std::int32_t i = 0; i < n && cursor_.col.get() > 0; ++i) {
        cursor_.col = Col{prev_tab_stop(cursor_.col.get())};
    }
    touch();
}

void Screen::set_scroll_region(int top, int bottom) {
    // DECSTBM (xterm CASE_DECSTBM): 1-based; 0/absent means the extremes,
    // and a bottom past the screen is the screen's last line. A region of
    // fewer than two lines is refused (nothing changes, the cursor stays).
    const int t = (top <= 0) ? 1 : top;
    const int b = (bottom <= 0 || bottom > size_.rows) ? size_.rows : bottom;
    if (t < b) {
        scroll_top_ = t - 1;
        scroll_bottom_ = b - 1;
        // Home -- the HOME POSITION, which DECOM makes the region's top-left
        // (DEC STD 070, xterm CursorSet(0, 0, flags), Ghostty, Alacritty) --
        // and a pending wrap is cancelled.
        cursor_set(0, 0);
        touch();
    }
}

void Screen::set_lr_margins(int left, int right) {
    // DECSLRM (xterm CASE_ANSI_SC under DECLRMM): as DECSTBM, by columns.
    const int l = (left <= 0) ? 1 : left;
    const int r = (right <= 0 || right > size_.cols) ? size_.cols : right;
    if (l < r) {
        scroll_left_ = l - 1;
        scroll_right_ = r - 1;
        // Home, as DECSTBM: the margin corner under DECOM (xterm
        // CursorSet(0, 0, flags)); a pending wrap is cancelled.
        cursor_set(0, 0);
        touch();
    }
}

// DECSC: everything the VT420 manual lists (position, SGR, charsets, wrap
// flag, origin mode, selective-erase attribute), plus the pending-wrap state.
// One slot per buffer, as in xterm (sc[whichBuf]).
void Screen::save_cursor() {
    SavedCursor &sc = saved_[on_alt_ ? 1 : 0];
    sc.saved = true;
    sc.pos = cursor_;
    sc.pen = pen_;
    sc.origin = origin_mode_;
    sc.autowrap = autowrap_;
    sc.wrap_pending = wrap_pending_;
    sc.protect = (pen_.attr & Attr::DecProtect) != Attr::None;
    sc.g0 = static_cast<std::uint8_t>(charset_g0_);
    sc.g1 = static_cast<std::uint8_t>(charset_g1_);
    sc.use_g1 = charset_use_g1_;
}

// DECRC (xterm CursorRestore). Never saved: home, default charsets.
void Screen::restore_cursor() {
    const SavedCursor &sc = saved_[on_alt_ ? 1 : 0];
    if (sc.saved) {
        charset_g0_ = static_cast<Charset>(sc.g0);
        charset_g1_ = static_cast<Charset>(sc.g1);
        charset_use_g1_ = sc.use_g1;
    } else {
        charset_g0_ = charset_g1_ = Charset::Ascii;
        charset_use_g1_ = false;
    }
    origin_mode_ = sc.origin;
    // DECRC restores attributes, origin mode and protection (xterm
    // DECSC_FLAGS), and the pending-wrap flag, but NOT autowrap itself.
    pen_ = sc.pen;  // carries its protection bits (DECSC saves the DECSCA state)
    if (sc.protect) protect_kind_ = Protect::dec;
    const std::int32_t row = sc.pos.row.get(), col = sc.pos.col.get();
    cursor_.row = Row{std::clamp(row, 0, size_.rows - 1)};
    cursor_.col = Col{std::clamp(col, 0, size_.cols - 1)};
    wrap_pending_ = sc.wrap_pending;
    touch();
}

// CSI ? Pm h / l — DEC private mode set/reset (xterm dpmodes).
void Screen::set_private_mode(int mode, bool set) {
    switch (mode) {
    case 1: // DECCKM — application cursor keys.
        app_cursor_keys_ = set;
        break;
    case 3: // DECCOLM: 80/132 columns. Only when allowed (?40); the host
            // does the actual resize. Clears the screen, resets margins, homes
            // (unless DECNCSM ?95).
        if (!allow_deccolm_) break;
        deccolm_ = set;
        if (size_.cols != (set ? 132 : 80))
            request_resize(Extent{set ? 132 : 80, size_.rows});
        scroll_top_ = 0;
        scroll_bottom_ = size_.rows - 1;
        scroll_left_ = 0;
        scroll_right_ = size_.cols - 1;
        lr_margins_ = false;
        reset_line_attrs();   // xterm set_column_mode: single width again
        if (!decncsm_) erase_in_display(2);
        cursor_ = Pos{};
        wrap_pending_ = false;
        break;
    case 4: decsclm_ = set; break;  // DECSCLM smooth scroll (no visual effect here)
    case 5:                          // DECSCNM reverse video (host inverts default colours)
        if (decscnm_ != set) { decscnm_ = set; stamp_all(); }
        break;
    case 6: // DECOM — origin mode: CUP/HVP/VPA become relative to the scroll
            // region (and left/right margins), and the cursor cannot leave it.
            // Setting or resetting it homes the cursor, per DEC STD 070.
        origin_mode_ = set;
        cursor_set(0, 0);
        break;
    case 7: // DECAWM — autowrap at right margin. (The Last Column Flag
            // stays: xterm's do_wrap outlives DECAWM, so a line filled with
            // it off wraps if it is turned back on before the next glyph.)
        autowrap_ = set;
        break;
    case 9: mouse_mode_ = set ? MouseMode::x10 : MouseMode::off; break; // X10 mouse
    case 12: cursor_blink_esc_ = set; break;  // att610 cursor blink
    case 25: cursor_shown_ = set; break;      // DECTCEM
    case 40: allow_deccolm_ = set; break;     // allow 80<->132
    case 41: curses_more_ = set; break;       // curses "more" fix (TAB after a full line)
    case 45: reverse_wrap_ = set; break;      // reverse wraparound
    case 1045: reverse_wrap_ext_ = set; break; // extended reverse wraparound
    case 66: app_keypad_ = set; break;        // DECNKM == DECKPAM/DECKPNM
    case 67: decbkm_ = set; break;            // DECBKM backarrow sends BS
    case 69: // DECLRMM (DECVSSM) — enable/disable left+right margins.
        // Setting it makes every line single width (DEC STD 070, xterm
        // set_left_right_margin_mode); resetting it drops the margins.
        lr_margins_ = set;
        if (set) reset_line_attrs();
        else { scroll_left_ = 0; scroll_right_ = size_.cols - 1; }
        break;
    case 95: if (decscl_level_ >= 5) decncsm_ = set; break; // DECNCSM (VT510)
    case 1000: mouse_mode_ = set ? MouseMode::normal : MouseMode::off; break;
    case 1002: mouse_mode_ = set ? MouseMode::button : MouseMode::off; break;
    case 1003: mouse_mode_ = set ? MouseMode::any : MouseMode::off; break;
    case 1004: focus_events_ = set; break;
    // Mouse coordinate encodings are mutually exclusive (xterm extend_coords).
    case 1005: case 1006: case 1015: case 1016:
        mouse_encoding_ = set ? mode : (mouse_encoding_ == mode ? 0 : mouse_encoding_);
        mouse_sgr_ = mouse_encoding_ == 1006 || mouse_encoding_ == 1016;
        break;
    case 1007: alt_scroll_ = set; break;
    case 1036: meta_sends_esc_ = set; break;
    case 1046: titeinhibit_ = !set; break;    // allow alternate screen switching
    case 47:   // alternate screen (xterm ALTBUF): switch, no clear
    case 1047: // alternate screen; clear it when LEAVING (xterm OPT_ALTBUF)
    case 1049: // save cursor, switch, clear (xterm OPT_ALTBUF_CURSOR)
        if (titeinhibit_) break;
        if (set) {
            if (mode == 1049) save_cursor();
            if (!on_alt_) enter_alt_screen();
            if (mode == 1049) erase_in_display(2);
        } else {
            if (on_alt_) {
                if (mode == 1047) erase_in_display(2);
                leave_alt_screen();
            }
            // xterm: 1049 reset is FromAlternate (nothing on the primary),
            // then CursorRestore -- always, so the cursor goes where DECSC
            // left it, or home.
            if (mode == 1049) restore_cursor();
        }
        break;
    case 1048: // save/restore cursor, as DECSC/DECRC
        if (titeinhibit_) break;
        if (set) save_cursor(); else restore_cursor();
        break;
    case 2004: bracketed_paste_ = set; break;
    case 5522: // paste events: only where the host answers OSC 5522
        if (!clipboard_capable_) return;
        paste_events_ = set;
        break;
    case 2026: // synchronized output: batch a frame, present atomically.
        if (set) {
            if (!sync_output_) sync_frozen_gen_ = generation_; // freeze at the
            sync_output_ = true;                                // start of the batch
        } else {
            sync_output_ = false; // unfreeze -> generation() jumps, host draws once
        }
        break;
    case 2027: grapheme_clusters_ = set; break;   // grapheme clustering (on by default)
    case 2031: // light/dark change notifications: from the side it is on now
        color_scheme_report_ = set;
        known_dark_ = dark_scheme();
        scheme_unheard_ = false;
        break;
    case 2048: in_band_resize_ = set; break;   // in-band resize reports
    case 2029: // passive mouse tracking (Contour's vt-extensions): the app gets
               // clicks and motion (SGR, button-event tracking implied), the
               // terminal keeps its wheel scrolling and text selection
        if (!passive_mouse_capable_) break;
        passive_mouse_ = set;
        if (set) {
            if (mouse_mode_ == MouseMode::off || mouse_mode_ == MouseMode::x10 || mouse_mode_ == MouseMode::normal) mouse_mode_ = MouseMode::button;
            mouse_encoding_ = 1006;
            mouse_sgr_ = true;
        } else {
            mouse_mode_ = MouseMode::off;  // (the spec: off clears every mouse mode and encoding)
            mouse_encoding_ = 0;
            mouse_sgr_ = false;
        }
        break;
    // DECSDM: sixels at the top-left corner, no scrolling, the cursor stays
    case 80: decsdm_ = set; break;
    // private sixel colour registers (xterm: on by default)
    case 1070:
        graphics_.set_sixel_private_colors(set);
        alt_graphics_.set_sixel_private_colors(set);
        break;
    // Modes xterm lets an app set and read back that have no effect on the
    // screen model (printer, NRCS, keyboard-mapping and font controls):
    // stored so DECRQM reports them truthfully. (8452, a sixel leaving the
    // cursor at its right, is read by cursor_past_picture.)
    case 18: case 19: case 35: case 42: case 44: case 46: case 1001: case 1010:
    case 1011: case 1014: case 1034: case 1035: case 1037: case 1039: case 1040:
    case 1041: case 1042: case 1043: case 1044: case 1050: case 1051: case 1052:
    case 1053: case 1060: case 1061: case 2001: case 2002: case 2003:
    case 2005: case 2006: case 8452:
        if (set) inert_modes_.insert(mode); else inert_modes_.erase(mode);
        break;
    default: return; // unknown: ignored, and reported as such by DECRQM
    }
    touch();
}

// CSI Pm h / l — ANSI modes (xterm ansi_modes).
void Screen::set_ansi_mode(int mode, bool set) {
    switch (mode) {
    case 2: kam_ = set; break;          // KAM: keyboard locked (host honours)
    case 4: insert_mode_ = set; break;  // IRM
    case 12: srm_ = set; break;         // SRM: local echo off when set
    case 20: newline_mode_ = set; break; // LNM
    default: return;
    }
    touch();
}

// DECRQM: report whether a mode is set (xterm do_dec_rqm / do_ansi_rqm).
// Pv: 0 not recognised, 1 set, 2 reset, 3 permanently set, 4 permanently reset.
void Screen::report_mode(int mode, bool priv) {
    enum : int { kUnknown = 0, kSet = 1, kReset = 2, kPermSet = 3, kPermReset = 4 };
    int pv = kUnknown;
    const auto b = [](bool on) { return on ? kSet : kReset; };

    if (priv) {
        switch (mode) {
        case 1:    pv = b(app_cursor_keys_); break;          // DECCKM
        case 2:    pv = kSet; break;                        // DECANM: ANSI, not VT52
        case 3:    pv = b(deccolm_); break;                 // DECCOLM
        case 4:    pv = b(decsclm_); break;                 // DECSCLM
        case 5:    pv = b(decscnm_); break;                 // DECSCNM
        case 6:    pv = b(origin_mode_); break;             // DECOM
        case 7:    pv = b(autowrap_); break;                 // DECAWM
        case 8:    pv = kPermReset; break;                  // DECARM: host autorepeat
        case 9:    pv = b(mouse_mode_ == MouseMode::x10); break;
        case 12:   pv = b(cursor_blink_esc_); break;
        case 18: case 19: case 35: case 42: case 44: case 46: case 1001: case 1010:
        case 1011: case 1014: case 1034: case 1035: case 1037: case 1039: case 1040:
        case 1041: case 1042: case 1043: case 1044: case 1050: case 1051: case 1052:
        case 1053: case 1060: case 1061: case 2001: case 2002: case 2003:
        case 2005: case 2006: case 8452:
            pv = b(inert_modes_.contains(mode));
            break;
        case 80:   pv = b(decsdm_); break;
        case 1070: pv = b(graphics_.sixel_private_colors()); break;
        case 25:   pv = b(cursor_shown_); break;            // DECTCEM
        case 40:   pv = b(allow_deccolm_); break;
        case 41:   pv = b(curses_more_); break;
        case 45:   pv = b(reverse_wrap_); break;
        case 47: case 1047: case 1049: pv = b(on_alt_); break;
        case 1048: pv = b(saved_[on_alt_ ? 1 : 0].saved); break;
        case 66:   pv = b(app_keypad_); break;              // DECNKM
        case 67:   pv = b(decbkm_); break;                  // DECBKM
        case 69:   pv = b(lr_margins_); break;              // DECLRMM
        case 95:   pv = b(decncsm_); break;                 // DECNCSM
        case 1000: pv = b(mouse_mode_ == MouseMode::normal); break;
        case 1002: pv = b(mouse_mode_ == MouseMode::button); break;
        case 1003: pv = b(mouse_mode_ == MouseMode::any); break;
        case 1004: pv = b(focus_events_); break;
        case 1005: case 1006: case 1015: case 1016: pv = b(mouse_encoding_ == mode); break;
        case 1007: pv = b(alt_scroll_); break;
        case 1036: pv = b(meta_sends_esc_); break;
        case 1045: pv = b(reverse_wrap_ext_); break;
        case 1046: pv = b(!titeinhibit_); break;
        case 2004: pv = b(bracketed_paste_); break;
        case 5522: pv = clipboard_capable_ ? b(paste_events_) : kUnknown; break;   // (kitty's clipboard spec)
        case 2026: pv = b(sync_output_); break;
        case 2027: pv = b(grapheme_clusters_); break;      // grapheme clustering
        case 2031: pv = b(color_scheme_report_); break;
        case 2048: pv = b(in_band_resize_); break;
        case 2029: pv = passive_mouse_capable_ ? b(passive_mouse_) : kUnknown; break;  // (Contour's spec)
        // DEC modes a VT520 has that make no sense for a soft terminal: xterm
        // reports them permanently reset, and so do we.
        case 10: case 11: case 13: case 14: case 16: case 34: case 36:
        case 53: case 57: case 58: case 59: case 60: case 61: case 64: case 68: case 73:
        case 81: case 96: case 97: case 98: case 99: case 100: case 101: case 102:
        case 103: case 104: case 106: case 108: case 109: case 110: case 111: case 112:
        case 113: case 114: case 115: case 116: case 117:
            pv = kPermReset;
            break;
        default:   pv = kUnknown; break;
        }
    } else {
        switch (mode) {
        case 2:  pv = b(kam_); break;            // KAM
        case 3:  pv = kReset; break;             // CRM (xterm: maybe reset)
        case 4:  pv = b(insert_mode_); break;    // IRM
        case 12: pv = b(srm_); break;            // SRM
        case 20: pv = b(newline_mode_); break;   // LNM
        case 1: case 5: case 7: case 10: case 11: case 13: case 14: case 15:
        case 16: case 17: case 18: case 19:
            pv = kPermReset; break;               // GATM SRTM VEM HEM PUM FEAM FETM MATM TTM SATM TSM EBM
        default: pv = kUnknown; break;
        }
    }

    std::string r = "\x1b[";
    if (priv) r += '?';
    r += std::to_string(mode);
    r += ';';
    r += std::to_string(pv);
    r += "$y";
    reply(r);
}

// XTSAVE / XTRESTORE (CSI ? Pm s / r): save/restore DEC private modes.
void Screen::xtsave(int mode) {
    bool v;
    switch (mode) {
    case 1: v = app_cursor_keys_; break;
    case 3: v = deccolm_; break;
    case 5: v = decscnm_; break;
    case 6: v = origin_mode_; break;
    case 7: v = autowrap_; break;
    case 12: v = cursor_blink_esc_; break;
    case 25: v = cursor_shown_; break;
    case 40: v = allow_deccolm_; break;
    case 45: v = reverse_wrap_; break;
    case 47: case 1047: case 1049: v = on_alt_; break;
    case 66: v = app_keypad_; break;
    case 67: v = decbkm_; break;
    case 69: v = lr_margins_; break;
    case 80: v = decsdm_; break;
    case 1070: v = graphics_.sixel_private_colors(); break;
    case 8452: v = inert_modes_.contains(8452); break;
    case 1000: v = mouse_mode_ == MouseMode::normal; break;
    case 1002: v = mouse_mode_ == MouseMode::button; break;
    case 1003: v = mouse_mode_ == MouseMode::any; break;
    case 1004: v = focus_events_; break;
    case 1005: case 1006: case 1015: case 1016: v = mouse_encoding_ == mode; break;
    case 1045: v = reverse_wrap_ext_; break;
    case 2004: v = bracketed_paste_; break;
    case 5522: v = paste_events_; break;
    default: return;
    }
    for (auto &[m, val] : saved_modes_)
        if (m == mode) { val = v; return; }
    if (saved_modes_.size() < 64) saved_modes_.emplace_back(mode, v);
}

void Screen::xtrestore(int mode) {
    for (const auto &[m, v] : saved_modes_)
        if (m == mode) { set_private_mode(mode, v); return; }
}

void Screen::set_title_mode(int m, bool on) {
    // xterm title modes: 0 set-in-hex, 1 query-in-hex, 2 set-UTF-8, 3
    // query-UTF-8. toe stores titles as UTF-8 either way; hex changes the
    // encoding on the wire.
    if (m == 0) title_set_hex_ = on;
    if (m == 1) title_hex_ = on;
    if (m == 2 || m == 3) title_utf8_ = on;
}

// A title as a window-op report sends it: hex when query-hex mode is on.
std::string Screen::title_for_report(const std::string &t) const {
    if (!title_hex_) return t;
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string h;
    for (const char ch : t) {
        const auto c = static_cast<unsigned char>(ch);
        h += kHex[c >> 4];
        h += kHex[c & 15];
    }
    return h;
}

// A title as an OSC 0/1/2 delivers it: decoded from hex in set-hex mode
// (an odd or invalid hex string is taken literally, as xterm does).
std::string Screen::title_from_osc(std::string_view t) const {
    if (!title_set_hex_ || t.size() % 2 != 0) return std::string(t);
    std::string out;
    for (std::size_t i = 0; i < t.size(); i += 2) {
        const auto nib = [](char c) {
            return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        };
        const int hi = nib(t[i]), lo = nib(t[i + 1]);
        if (hi < 0 || lo < 0) return std::string(t);
        out += static_cast<char>(hi * 16 + lo);
    }
    return out;
}

// XTREPORTSGR (xterm xtermReportSGR + xtermFormatSGR): the attributes and
// colours common to every cell of a rectangle, as an SGR string.
std::string Screen::report_sgr(const Rect &rc) const {
    Attr common = static_cast<Attr>(0xffff);
    std::optional<Color> fg, bg;
    bool fg_same = true, bg_same = true, first = true;
    bool dbl = true; // every cell double-underlined (xterm ATR_DBL_UNDER, SGR 21)
    for (int r = rc.top; r <= rc.bottom; ++r) {
        for (int c = rc.left; c <= rc.right; ++c) {
            const Pen &p = at(Row{r}, Col{c}).pen;
            common &= p.attr;
            dbl = dbl && has(p.attr, Attr::Underline) && p.underline == Underline::Double;
            if (first) { fg = p.fg; bg = p.bg; first = false; continue; }
            if (!(p.fg == *fg)) fg_same = false;
            if (!(p.bg == *bg)) bg_same = false;
        }
    }
    std::string s = "\x1b[0";
    if (has(common, Attr::Bold)) s += ";1";
    if (has(common, Attr::Underline) && !dbl) s += ";4";
    if (has(common, Attr::Blink)) s += ";5";
    if (has(common, Attr::Reverse)) s += ";7";
    if (has(common, Attr::Hidden)) s += ";8";
    if (has(common, Attr::Faint)) s += ";2";
    if (has(common, Attr::Italic)) s += ";3";
    if (has(common, Attr::Strike)) s += ";9";
    if (dbl) s += ";21";
    const auto color = [&](const Color &col, bool is_fg) {
        if (auto ix = col.as<IndexedColor>()) {
            const int n = ix->index;
            if (n >= 16) s += (is_fg ? ";38:5:" : ";48:5:") + std::to_string(n);
            else s += ";" + std::to_string(n >= 8 ? (is_fg ? 90 : 100) + n - 8 : (is_fg ? 30 : 40) + n);
        } else if (auto tc = col.as<TrueColor>()) {
            s += is_fg ? ";38:2::" : ";48:2::";
            s += std::to_string(tc->rgb.r) + ':' + std::to_string(tc->rgb.g) + ':' + std::to_string(tc->rgb.b);
        }
    };
    if (fg && fg_same) color(*fg, true);
    if (bg && bg_same) color(*bg, false);
    return s + 'm';
}

// XTWINOPS (CSI Ps ; Ps ; Ps t), xterm window_ops. A library has no window,
// so the window-manager ops (move, iconify, raise, resize) are reported to
// the host via the reported sizes only; every REPORT is answered.
void Screen::window_op(std::span<const int> p, std::uint32_t omitted) {
    const int op = param_raw(p, 0, 0);
    const auto rep = [&](int a, int b, int c) {
        reply("\x1b[" + std::to_string(a) + ';' + std::to_string(b) + ';' + std::to_string(c) + 't');
    };
    const auto emit = [&](Cmd c) { if (pending_) pending_->emplace_back(std::move(c)); };
    const int cw = cell_w_ > 0 ? cell_w_ : 10, ch = cell_h_ > 0 ? cell_h_ : 20;
    const Extent disp = display_.cols > 0 ? display_ : size_;
    const auto resize_to = [&](int cols, int rows) {
        cols = std::clamp(cols, 2, 1000);
        rows = std::clamp(rows, 2, 1000);
        if (cols != size_.cols || rows != size_.rows) request_resize(Extent{cols, rows});
    };
    // xterm: an omitted size keeps the current one, 0 means the display's.
    const auto dim = [&](std::size_t i, int cur, int display) {
        if (i >= p.size() || (i < 32 && ((omitted >> i) & 1u))) return cur; // DEFAULT: keep
        return p[i] == 0 ? display : p[i];                                    // 0: the display's
    };
    using K = WindowOp::Kind;
    switch (op) {
    case 1: iconified_ = false; emit(WindowOp{K::deiconify}); break;
    case 2: iconified_ = true; emit(WindowOp{K::iconify}); break;
    case 3: // move to x;y (pixels)
        window_x_ = param_raw(p, 1, 0);
        window_y_ = param_raw(p, 2, 0);
        emit(WindowOp{K::move, window_x_, window_y_});
        break;
    case 4: // resize text area to height;width pixels
        resize_to(dim(2, size_.cols * cw, disp.cols * cw) / cw, dim(1, size_.rows * ch, disp.rows * ch) / ch);
        break;
    case 5: emit(WindowOp{K::raise}); break;
    case 6: emit(WindowOp{K::lower}); break;
    case 7: emit(WindowOp{K::refresh}); break;
    case 8: // resize text area to rows;cols
        resize_to(dim(2, size_.cols, disp.cols), dim(1, size_.rows, disp.rows));
        break;
    case 9:   // maximize: 0 restore, 1 both, 2 vertically, 3 horizontally
    case 10: { // full-screen: 0 leave, 1 enter, 2 toggle
        int which = param_raw(p, 1, 0);
        if (op == 10 && which == 2) which = maximized_ ? 0 : 1;
        if (which == 0) {
            if (maximized_) resize_to(restore_size_.cols, restore_size_.rows);
            maximized_ = false;
            emit(WindowOp{K::restore});
        } else {
            if (!maximized_) restore_size_ = size_;
            maximized_ = true;
            const bool h = op == 10 || which == 1 || which == 3, v = op == 10 || which == 1 || which == 2;
            resize_to(h ? disp.cols : size_.cols, v ? disp.rows : size_.rows);
            emit(WindowOp{op == 10 ? K::fullscreen : K::maximize});
        }
        break;
    }
    case 11: reply(iconified_ ? "\x1b[2t" : "\x1b[1t"); break;  // window state
    case 13: rep(3, window_x_, window_y_); break;                // position
    case 14: rep(4, size_.rows * ch, size_.cols * cw); break;    // text area / window, pixels
    case 15: rep(5, disp.rows * ch, disp.cols * cw); break;      // display, pixels
    case 16: rep(6, ch, cw); break;                              // cell size, pixels
    case 18: rep(8, size_.rows, size_.cols); break;              // text area, cells
    case 19: rep(9, disp.rows, disp.cols); break;                // display, cells
    case 20: reply("\x1b]L" + title_for_report(icon_title_) + "\x1b\\"); break;   // icon label
    case 21: reply("\x1b]l" + title_for_report(window_title_) + "\x1b\\"); break; // window title
    case 22: { // push title(s): 0 both, 1 icon, 2 window (xterm xtermPushTitle)
        const int which = param_raw(p, 1, 0);
        TitleEntry e;
        if (which != 2) e.icon = icon_title_;
        if (which != 1) e.window = window_title_;
        if (title_stack_.size() >= 10) title_stack_.erase(title_stack_.begin());
        title_stack_.push_back(std::move(e));
        break;
    }
    case 23: { // pop title(s); a half not saved comes from deeper entries
        const int which = param_raw(p, 1, 0);
        if (title_stack_.empty()) break;
        TitleEntry e = std::move(title_stack_.back());
        title_stack_.pop_back();
        for (auto it = title_stack_.rbegin(); it != title_stack_.rend() && (!e.icon || !e.window); ++it) {
            if (!e.icon && it->icon) e.icon = it->icon;
            if (!e.window && it->window) e.window = it->window;
        }
        if (which != 2 && e.icon) icon_title_ = *e.icon;
        if (which != 1 && e.window) set_window_title(*e.window);
        break;
    }
    default:
        if (op >= 24) resize_to(size_.cols, op); // DECSLPP: lines per page
        break;
    }
}

void Screen::set_window_title(std::string t) {
    window_title_ = std::move(t);
    if (pending_) pending_->emplace_back(SetTitle{window_title_});
}

// Kitty keyboard protocol flag management. The private marker selects the op:
//   CSI ? u        query   -> reply CSI ? <flags> u
//   CSI > flags u  push    (a new stack level with `flags`)
//   CSI < n u      pop     n levels (default 1)
//   CSI = flags ; mode u   set current level's flags (mode 1=set,2=or,3=and-not)
void Screen::kitty_keyboard(const vt::CsiDispatch &d) {
    const auto p = d.params;
    auto &stack = kitty_stack_[on_alt_ ? 1 : 0];  // each screen its own (the kitty spec)
    switch (d.marker) {
    case '?': { // query the active flags
        std::string r = "\x1b[?";
        r += std::to_string(static_cast<int>(stack.back()));
        r += 'u';
        reply(r);
        break;
    }
    case '>': { // push a new level
        const auto flags = static_cast<std::uint8_t>(param_raw(p, 0, 0) & 0x1F);
        // Bound the stack so a hostile stream can't grow it without limit.
        if (stack.size() < 256) stack.push_back(flags);
        else stack.back() = flags;
        break;
    }
    case '<': { // pop n levels (but never the base level)
        int n = param_or(p, 0, 1);
        while (n-- > 0 && stack.size() > 1) stack.pop_back();
        break;
    }
    case '=': { // set the active level's flags per mode
        const auto flags = static_cast<std::uint8_t>(param_raw(p, 0, 0) & 0x1F);
        const int mode = param_or(p, 1, 1);
        std::uint8_t &cur = stack.back();
        switch (mode) {
        case 1: cur = flags; break;                    // set
        case 2: cur = static_cast<std::uint8_t>(cur | flags); break;   // or
        case 3: cur = static_cast<std::uint8_t>(cur & ~flags); break;  // and-not
        default: cur = flags; break;
        }
        break;
    }
    default: break;
    }
}

// DECSTR (CSI ! p): soft reset. Restores the ANSI/DEC state a well-behaved app
// expects at startup WITHOUT clearing the screen (that's RIS's job): SGR pen,
// cursor modes, scroll region, cursor shape, saved cursor, and kitty flags.
// DECSTR (CSI ! p), as xterm's ReallyReset(soft): keeps the screen; resets
// the pen, IRM, DECOM, margins, DECCKM/DECKPAM/KAM, charsets, DECSCA, the
// cursor shape and visibility, then saves the cursor at home.
void Screen::soft_reset() {
    pen_ = Pen{};
    cursor_shown_ = true;
    cursor_style_ = {};
    autowrap_ = true;
    reverse_wrap_ = reverse_wrap_ext_ = false;
    insert_mode_ = false;
    origin_mode_ = false;
    app_cursor_keys_ = false;
    app_keypad_ = false;
    charset_g0_ = charset_g1_ = Charset::Ascii;
    charset_use_g1_ = false;
    protect_kind_ = Protect::off;
    pen_.attr &= ~(Attr::DecProtect | Attr::IsoProtect);
    scroll_top_ = 0;
    scroll_bottom_ = size_.rows - 1;
    scroll_left_ = 0;
    scroll_right_ = size_.cols - 1;
    lr_margins_ = false;
    kitty_stack_[on_alt_ ? 1 : 0].assign(1, 0);
    modify_other_keys_ = 0;
    // (a pending wrap stays: xterm's soft reset leaves do_wrap as it is)
    save_cursor();
    saved_[on_alt_ ? 1 : 0].pos = Pos{};
    touch();
}

// --- DEC rectangular area operations (VT420), as xterm screen.c ----------
//
// A rectangle arrives as 1-based Pt;Pl;Pb;Pr. Absent/0 values default to the
// page edges; in origin mode the coordinates are relative to the margins and
// clamped to them (xterm xtermParseRect / limitedParseRow/Col). Returns the
// 0-based inclusive box, or nullopt if empty (xterm validRect).
std::optional<Screen::Rect> Screen::parse_rect(std::span<const int> p, std::size_t at) const {
    const int min_row = origin_mode_ ? scroll_top_ : 0;
    const int max_row = origin_mode_ ? scroll_bottom_ : size_.rows - 1;
    const int min_col = origin_mode_ ? margin_left() : 0;
    const int max_col = origin_mode_ ? margin_right() : size_.cols - 1;
    const auto get = [&](std::size_t i, int dft_1based, bool is_row) {
        const int v = (at + i < p.size() && p[at + i] > 0) ? p[at + i] : -1;
        int x = v < 0 ? dft_1based - 1 : v - 1 + (origin_mode_ ? (is_row ? scroll_top_ : margin_left()) : 0);
        return is_row ? std::clamp(x, min_row, max_row) : std::clamp(x, min_col, max_col);
    };
    Rect r{get(0, min_row + 1, true), get(1, min_col + 1, false), get(2, max_row + 1, true),
           get(3, max_col + 1, false)};
    if (r.top > r.bottom || r.left > r.right) return std::nullopt;
    return r;
}

// DECFRA / DECERA (xterm ScrnFillRectangle): every cell takes `cp` and the
// current rendition (colours included); a wide glyph cut by an edge is
// blanked whole. DECERA honours ISO protection (plain erase).
void Screen::fill_rect(const Rect &rc, char32_t cp, bool erase) {
    const Attr guard = erase ? erase_guard(false) : Attr::None;
    Pen pen = pen_;
    pen.attr &= ~(Attr::DecProtect | Attr::IsoProtect);
    for (int row = rc.top; row <= rc.bottom; ++row) {
        stamp(row);
        for (int col = rc.left; col <= rc.right; ++col) {
            Cell &c = at(Row{row}, Col{col});
            if (guard != Attr::None && (c.pen.attr & guard) != Attr::None) continue;
            c = Cell{cp, erase ? blank_cell().pen : pen, 1, 0, 0};
        }
    }
    // a wide glyph cut by an edge goes whole -- after the fill, so a
    // protected glyph the fill kept is never half-erased by the cleanup
    heal_edges(rc.top, rc.bottom, rc.left, rc.right);
    touch();
}

// DECSERA (xterm ScrnWipeRectangle): blank, keeping DEC-protected cells only
// (unlike DECSED/DECSEL, xterm's DECSERA ignores ISO protection).
void Screen::selective_erase_rect(const Rect &rc) {
    for (int row = rc.top; row <= rc.bottom; ++row) erase_span(row, rc.left, rc.right + 1, Attr::DecProtect);
    touch();
}

// DECCRA (xterm ScrnCopyRectangle): copy through a buffer (so overlapping
// source and destination work), clipped to the page (or margins in DECOM).
void Screen::copy_rect(const Rect &src, std::span<const int> p) {
    // Destination is Pdt;Pdl only (xterm parses just 2 params here; Pdp, the
    // page, follows and is ignored), so take a 2-element view.
    const std::span<const int> dst_p = p.size() > 5 ? p.subspan(5, std::min<std::size_t>(2, p.size() - 5)) : std::span<const int>{};
    const auto dst0 = parse_rect(dst_p, 0);
    if (!dst0) return;
    const int h = src.bottom - src.top + 1, w = src.right - src.left + 1;
    std::vector<Cell> buf;
    buf.reserve(static_cast<std::size_t>(h) * static_cast<std::size_t>(w));
    for (int r = src.top; r <= src.bottom; ++r)
        for (int c = src.left; c <= src.right; ++c) buf.push_back(at(Row{r}, Col{c}));
    const int max_row = origin_mode_ ? scroll_bottom_ : size_.rows - 1;
    const int max_col = origin_mode_ ? margin_right() : size_.cols - 1;
    for (int j = 0; j < h; ++j) {
        const int r = dst0->top + j;
        if (r > max_row) break;
        stamp(r);
        int last = dst0->left - 1;
        for (int k = 0; k < w; ++k) {
            const int c = dst0->left + k;
            if (c > max_col) break;
            clean_wide_at(Row{r}, c);
            at(Row{r}, Col{c}) = buf[static_cast<std::size_t>(j * w + k)];
            last = c;
        }
        // the copy may carry half a glyph in at either edge
        if (last >= dst0->left) heal_edges(r, r, dst0->left, last);
    }
    touch();
}

// DECCARA / DECRARA (xterm ScrnMarkRectangle): set/clear (or toggle) the
// rendition bits named by SGR codes 0,1,4,5,7,8 (+22..28 to clear), either
// over the exact box (DECSACE 2) or the character STREAM from the top-left to
// the bottom-right corner (DECSACE 0/1, the default).
void Screen::mark_rect(const Rect &rc, std::span<const int> sgr, bool reverse) {
    constexpr Attr kMask = Attr::Bold | Attr::Underline | Attr::Blink | Attr::Reverse;
    const auto apply = [&](Attr a) {
        if (sgr.empty()) return reverse ? a ^ kMask : a & ~kMask;
        for (int code : sgr) {
            Attr bit = Attr::None;
            bool clr = false;
            switch (code) {
            case 0: bit = kMask; clr = true; break;
            case 1: bit = Attr::Bold; break;
            case 4: bit = Attr::Underline; break;
            case 5: bit = Attr::Blink; break;
            case 7: bit = Attr::Reverse; break;
            case 8: bit = Attr::Hidden; break;
            case 22: if (!reverse) { bit = Attr::Bold | Attr::Faint; clr = true; } break;
            case 24: if (!reverse) { bit = Attr::Underline; clr = true; } break;
            case 25: if (!reverse) { bit = Attr::Blink; clr = true; } break;
            case 27: if (!reverse) { bit = Attr::Reverse; clr = true; } break;
            case 28: if (!reverse) { bit = Attr::Hidden; clr = true; } break;
            default: break;
            }
            if (bit == Attr::None) continue;
            if (reverse) a ^= bit;
            else if (clr) a &= ~bit;
            else a |= bit;
        }
        return a;
    };
    const bool exact = decsace_ == 2;
    for (int row = rc.top; row <= rc.bottom; ++row) {
        const int l = (exact || row == rc.top) ? rc.left : 0;
        const int r = (exact || row == rc.bottom) ? rc.right : size_.cols - 1;
        stamp(row);
        for (int col = l; col <= r; ++col) {
            Cell &c = at(Row{row}, Col{col});
            c.pen.attr = apply(c.pen.attr);
        }
    }
    touch();
}

void Screen::enter_alt_screen() {
    if (on_alt_) return;
    // O(1) buffer swap: move the primary (grid + scrollback) into alt_ring_ and
    // bring in the alt buffer. As in xterm (ToAlternate/SwitchBufs), the alt
    // buffer keeps whatever it held last time (47/1047 don't clear on entry;
    // 1049 clears explicitly), the cursor does NOT move, and the margins are
    // shared between the buffers.
    std::swap(ring_, alt_ring_);
    std::swap(graphics_, alt_graphics_);   // each screen has its own pictures
    if (ring_.rows() != size_.rows || ring_.cols() != size_.cols || !alt_used_)
        ring_.reset(size_.rows, size_.cols, /*scroll=*/0, blank_cell());
    alt_used_ = true;
    scroll_offset_ = 0; // alt screen has no scrollback
    on_alt_ = true;
    kitty_stack_[1].assign(1, 0); // a fresh keyboard stack for the program that wants this screen
    clamp_cursor();
    stamp_all();
    touch();
}

void Screen::leave_alt_screen() {
    if (!on_alt_) return;
    // Swap the primary buffer back in — O(1), and its scrollback + content are
    // exactly as they were on enter(). Stash the (now-inactive) alt buffer back
    // in alt_ring_ so its allocation is reused next time.
    std::swap(ring_, alt_ring_);
    std::swap(graphics_, alt_graphics_);
    // The primary is back: from here on its history (the log's rows too)
    // counts -- a reflow below reads hist_rows(), which hides the log on alt.
    on_alt_ = false;
    // If the window was resized while on the alt screen, the restored primary
    // ring is at the OLD dims; reflow/reconcile it to the current size.
    if (ring_.rows() != size_.rows || ring_.cols() != size_.cols) {
        const Extent cur = size_;
        const Extent old{ring_.cols(), ring_.rows()};
        size_ = old;              // reflow() reads size_ as the OLD size
        // The cursor is the alt screen's, at the new size: reflow reads it as
        // a row of the old grid, and a row past it is no row at all.
        cursor_.row = Row{std::clamp(cursor_.row.get(), 0, std::max(old.rows - 1, 0))};
        cursor_.col = Col{std::clamp(cursor_.col.get(), 0, std::max(old.cols - 1, 0))};
        const auto hist0 = static_cast<std::int64_t>(log_.rows()) + static_cast<std::int64_t>(ring_.scrollback());
        reflow(old, cur);
        size_ = cur;
        reflow_pictures(hist0);
    }
    clamp_cursor();
    stamp_all();
    touch();
}

void Screen::move_cursor_abs(Row r, Col c) {
    wrap_pending_ = false;
    cursor_.row = Row{std::clamp(r.get(), 0, size_.rows - 1)};
    cursor_.col = Col{std::clamp(c.get(), 0, size_.cols - 1)};
    touch();
}

// xterm CursorDown / CursorUp: stop at the region's edge unless the cursor
// starts beyond it (then the screen edge). CNL/CPL add a carriage return.
void Screen::move_cursor_vert(std::int32_t delta, bool to_first_col) {
    const std::int32_t r = cursor_.row.get();
    std::int32_t next = r + delta;
    if (delta > 0) {
        const std::int32_t max = r > scroll_bottom_ ? size_.rows - 1 : scroll_bottom_;
        next = std::min(next, max);
    } else {
        const std::int32_t min = r < scroll_top_ ? 0 : scroll_top_;
        next = std::max(next, min);
    }
    cursor_.row = Row{std::clamp(next, 0, size_.rows - 1)};
    wrap_pending_ = false;
    if (to_first_col) carriage_return();
    touch();
}

// xterm CursorForward: bounded by the right margin under DECLRMM unless the
// cursor is already past it; by the line's last column otherwise.
void Screen::move_cursor_horiz(std::int32_t delta) {
    const std::int32_t c = cursor_.col.get();
    std::int32_t max = size_.cols - 1;
    if (lr_margins_) {
        max = scroll_right_;
        if (c > max) max = size_.cols - 1;
    } else if (grid_line_attr(cursor_.row.get()) != LineAttr::normal) {
        max = line_last_col(cursor_.row.get());  // double-width line (xterm LineMaxCol)
    }
    cursor_.col = Col{std::clamp(c + delta, 0, max)};
    wrap_pending_ = false;
    touch();
}

// xterm CursorSet: (row, col) are 0-based and, in origin mode, relative to
// the margins, which then also bound the cursor.
void Screen::cursor_set(std::int32_t row, std::int32_t col) {
    std::int32_t max_col = size_.cols - 1, max_row = size_.rows - 1;
    if (origin_mode_) {
        col += margin_left_abs();
        max_col = margin_right_abs();
        row += scroll_top_;
        max_row = scroll_bottom_;
    }
    cursor_.col = Col{std::clamp(col, 0, max_col)};
    cursor_.row = Row{std::clamp(row, 0, max_row)};
    wrap_pending_ = false;
    touch();
}

// xterm CursorRow / CursorCol: the cursor as CursorSet would take it back.
std::int32_t Screen::cursor_row_rel() const noexcept {
    return cursor_.row.get() - (origin_mode_ ? scroll_top_ : 0);
}
std::int32_t Screen::cursor_col_rel() const noexcept {
    return cursor_.col.get() - (origin_mode_ ? margin_left_abs() : 0);
}

void Screen::move_cursor_origin(Row r, Col c) { cursor_set(r.get(), c.get()); }

// Blank [c0, c1) of a live row, skipping cells guarded under `guard` (the
// protection attr bits that make a cell survive this erase). Fast span path
// when nothing on screen is protected.
void Screen::erase_span(std::int32_t r, std::int32_t c0, std::int32_t c1, Attr guard) {
    c0 = std::max(c0, 0);
    c1 = std::min(c1, size_.cols);
    if (c0 >= c1) return;
    stamp(r);
    if (guard == Attr::None || !any_protected_) {
        // a wide glyph cut by either edge goes whole (its other half is
        // outside the span): no half glyph is left on the row
        clean_wide_at(Row{r}, c0);
        clean_wide_at(Row{r}, c1 - 1);
        ring_.blank_view_span(r, c0, c1, blank_cell());
        return;
    }
    const Cell b = blank_cell();
    for (std::int32_t c = c0; c < c1; ++c) {
        Cell &cell = at(Row{r}, Col{c});
        if ((cell.pen.attr & guard) != Attr::None) continue;
        clean_wide_at(Row{r}, c);
        cell = b;
    }
}

// Which protection survives an erase. Plain erases (ED/EL/ECH/DECERA...)
// honour ISO protection only, and only while ISO protection is the selected
// kind (xterm: DECSCA after SPA turns ISO protection off for them); the
// selective erases (DECSED/DECSEL/DECSERA) honour DEC protection only.
Attr Screen::erase_guard(bool selective) const noexcept {
    // xterm keeps ISO protection in force for DECSED/DECSEL too, for
    // backward compatibility (esctest records it as an xterm "known bug").
    if (selective) return Attr::DecProtect | (protect_kind_ == Protect::iso ? Attr::IsoProtect : Attr::None);
    return protect_kind_ == Protect::iso ? Attr::IsoProtect : Attr::None;
}

void Screen::erase_in_line(int mode, bool selective) {
    const std::int32_t r = cursor_.row.get();
    const Attr g = erase_guard(selective);
    switch (mode) {
    case 0: // cursor to end of line
        erase_span(r, cursor_.col.get(), size_.cols, g);
        // The row's tail is now blank, so it can't continue onto the next
        // row. Shells redraw prompts with CR + EL over rows they filled.
        if (!wrap_pending_) set_wrapped(r, false);
        break;
    case 1: erase_span(r, 0, cursor_.col.get() + 1, g); break; // start to cursor
    case 2: // whole line
        erase_span(r, 0, size_.cols, g);
        set_wrapped(r, false); // an erased line no longer soft-wraps
        break;
    default: return;
    }
    wrap_pending_ = false;   // xterm ClearInLine2: ResetWrap, every mode
    touch();
}

void Screen::erase_in_display(int mode, bool selective) {
    const Attr g = erase_guard(selective);
    const bool fast = g == Attr::None || !any_protected_;
    const int asked = mode;
    // xterm: ED 0 from home, or ED 1 from the last cell, is ED 2.
    if (mode == 0 && cursor_.row.get() == 0 && cursor_.col.get() == 0) mode = 2;
    if (mode == 1 && cursor_.row.get() == size_.rows - 1 && cursor_.col.get() == size_.cols - 1) mode = 2;
    switch (mode) {
    case 0: // cursor to end of screen
        erase_in_line(0, selective);
        for (std::int32_t rr = cursor_.row.get() + 1; rr < size_.rows; ++rr) {
            erase_span(rr, 0, size_.cols, g);
            ring_.set_view_wrapped(rr, false);
            if (fast) ring_.set_view_attr(rr, 0);   // a cleared row is single width (xterm ClearBufRows)
        }
        break;
    case 1: // start of screen to cursor
        for (std::int32_t rr = 0; rr < cursor_.row.get(); ++rr) {
            erase_span(rr, 0, size_.cols, g);
            ring_.set_view_wrapped(rr, false);
            if (fast) ring_.set_view_attr(rr, 0);
        }
        erase_in_line(1, selective);
        break;
    case 2: // entire screen
        if (fast) {
            const Cell b = blank_cell();
            for (std::int32_t r = 0; r < size_.rows; ++r) {
                ring_.blank_view_row(r, b);
                ring_.set_view_wrapped(r, false);
            }
            stamp_all();
        } else {
            for (std::int32_t r = 0; r < size_.rows; ++r) erase_span(r, 0, size_.cols, g);
        }
        // ED 2 (as sent: `clear`), not an ED 0 from home, removes the
        // screen's pictures too
        if (asked == 2 && !selective) graphics_.clear_screen(cell_w_, cell_h_);
        break;
    case 3: // xterm "erase saved lines": the scrollback only; the screen stays
        // (`clear` sends ED 2 then ED 3). On the alternate screen the saved
        // lines are the primary's: the log's and those in its (parked) ring.
        if (selective) break;
        if (!on_alt_) ring_.reset_scrollback();
        else alt_ring_.reset_scrollback();
        log_.clear();
        scroll_offset_ = 0;
        if (!on_alt_) graphics_.clear_history(cell_w_, cell_h_);
        stamp_all();
        break;
    default: return;
    }
    wrap_pending_ = false;
    touch();
}

void Screen::csi(const vt::CsiDispatch &d) {
    const auto p = d.params;
    // DECSCL: a terminal set to a lower conformance level ignores the
    // controls that level lacks (xterm gates these on vtXX_level). Off the
    // hot path: the default level is 5, and plain CSIs never take this branch.
    if (decscl_level_ < 4) [[unlikely]] {
        const std::string_view I = d.intermediates;
        const bool vt420 = (I == "$" && (d.final == 'x' || d.final == 'z' || d.final == '{' || d.final == 'v' ||
                                          d.final == 'r' || d.final == 't')) ||
                           (I == "*" && (d.final == 'x' || d.final == 'y' || d.final == '|')) ||
                           (I == "'" && (d.final == '}' || d.final == '~')) ||
                           (I.empty() && !d.private_marker && d.final == 's' && lr_margins_);
        if (vt420) return;
        if (decscl_level_ < 3 && I == "$" && d.final == 'p') return; // DECRQM
    }
    switch (d.final) {
    case 'A': move_cursor_vert(-param_or(p, 0, 1), false); break;             // CUU
    case 'B': move_cursor_vert(param_or(p, 0, 1), false); break;              // CUD
    case 'C': move_cursor_horiz(param_or(p, 0, 1)); break;                    // CUF
    case 'D': cursor_back(param_or(p, 0, 1)); break;                          // CUB (reverse-wraps)
    case 'E': move_cursor_vert(param_or(p, 0, 1), true); break;               // CNL
    case 'F': move_cursor_vert(-param_or(p, 0, 1), true); break;              // CPL
    // Absolute/relative positioning all go through cursor_set (xterm
    // CursorSet): coordinates are relative to the margins in origin mode,
    // and the cursor is clamped to them there, to the screen otherwise.
    case 'G':                                                                 // CHA
    case '`':                                                                 // HPA
        cursor_set(cursor_row_rel(), param_or(p, 0, 1) - 1);
        break;
    case 'a': cursor_set(cursor_row_rel(), cursor_col_rel() + param_or(p, 0, 1)); break; // HPR
    case 'd': cursor_set(param_or(p, 0, 1) - 1, cursor_col_rel()); break;     // VPA
    case 'e': cursor_set(cursor_row_rel() + param_or(p, 0, 1), cursor_col_rel()); break; // VPR
    case 'H':
    case 'f': // CUP / HVP
        cursor_set(param_or(p, 0, 1) - 1, param_or(p, 1, 1) - 1);
        break;
    case 'J': erase_in_display(param_raw(p, 0, 0), d.private_marker && d.marker == '?'); break; // ED / DECSED
    case 'K': erase_in_line(param_raw(p, 0, 0), d.private_marker && d.marker == '?'); break;    // EL / DECSEL
    case 'L': insert_lines(param_or(p, 0, 1)); break;      // IL
    case 'M': delete_lines(param_or(p, 0, 1)); break;      // DL
    case '@': insert_chars(param_or(p, 0, 1)); break;      // ICH
    case 'P': delete_chars(param_or(p, 0, 1)); break;      // DCH
    case 'X': erase_chars(param_or(p, 0, 1)); break;       // ECH
    case 'S': // SU, or XTSMGRAPHICS (CSI ? Pi;Pa;Pv S)
        if (!d.private_marker && d.intermediates.empty()) scroll_up(param_or(p, 0, 1));
        else if (d.marker == '?' && d.intermediates.empty()) xtsmgraphics(p);
        break;
    case 'I': cursor_tab(param_or(p, 0, 1)); break;        // CHT
    case 'Z': cursor_back_tab(param_or(p, 0, 1)); break;   // CBT
    case 'g': clear_tab_stop(param_raw(p, 0, 0)); break;   // TBC
    case 'm':
        if (d.intermediates.empty() && !d.private_marker) apply_sgr(p, d.sub); // SGR
        else if (d.private_marker && d.marker == '>' && d.intermediates.empty()) {
            // XTMODKEYS (CSI > Pp ; Pv m): only modifyOtherKeys (Pp 4) changes
            // what keys send; no value (or CSI > 4 n, XTMODKEYS reset) is off
            if (param_raw(p, 0, 0) == 4) modify_other_keys_ = std::clamp(param_raw(p, 1, 0), 0, 3);
        }
        break;
    default:
        csi_cold(d); // the rarely used controls, out of line: keeps this frame small
        break;
    }
}

// The less frequent CSI controls (reports, rectangles, modes, window ops).
// Out of line so csi()'s hot cases (cursor motion, SGR, erase) don't pay for
// their stack frame.
TOE_NOINLINE void Screen::csi_cold(const vt::CsiDispatch &d) {
    const auto p = d.params;
    switch (d.final) {
    case 'b': { // REP — repeat the last printed char Ps times
        if (last_char_ != 0) {
            long long n = param_or(p, 0, 1);
            // Bounded work (CSI 65535 b is five bytes), the exact screen: once
            // the region has been filled, every further line's worth of the
            // glyph scrolls in a line identical to the rest, so a count past
            // that is cut by whole lines -- what is left is congruent to it,
            // and the screen and cursor end where the full count leaves them
            // (only identical lines of scrollback are spared). Without
            // autowrap, a line's worth is all that can matter.
            const long long w = std::max(1, char_width(last_char_));
            const long long width = lr_margins_ ? scroll_right_ - scroll_left_ + 1 : line_last_col(cursor_.row.get()) + 1;
            const long long per_line = std::max(1LL, width / w);
            // (fill: the region filled, plus the first line, which may start
            // anywhere -- left of the margins, it runs to the right one)
            const long long fill = static_cast<long long>(size_.rows + 1) * per_line + size_.cols;
            if (!autowrap_) n = std::min(n, per_line + 1);
            else if (n > 2 * fill) n = fill + (n - fill) % per_line;
            for (long long i = 0; i < n; ++i) put(last_char_);
        }
        break;
    }
    case 'x':
        if (d.intermediates == "$") { // DECFRA: CSI Pch;Pt;Pl;Pb;Pr $ x
            // Pch defaults to SPACE; DEC allows GL/GR (32..126, 160..255),
            // xterm also any printable Unicode (width > 0).
            const int ch = param_or(p, 0, ' ') <= 0 ? ' ' : param_or(p, 0, ' ');
            const bool latin1 = (ch >= 32 && ch <= 126) || (ch >= 160 && ch <= 255);
            if (latin1 || (ch >= 256 && ch <= 0x10FFFF && char_width(static_cast<char32_t>(ch)) > 0))
                if (auto rc = parse_rect(p, 1)) fill_rect(*rc, static_cast<char32_t>(ch), false);
        } else if (d.intermediates == "*") { // DECSACE: CSI Ps * x
            decsace_ = param_raw(p, 0, 0);
        }
        break;
    case 'z':
        if (d.intermediates == "$") { // DECERA: CSI Pt;Pl;Pb;Pr $ z
            if (auto rc = parse_rect(p, 0)) fill_rect(*rc, U' ', true);
        }
        break;
    case '{':
        if (d.intermediates == "$") { // DECSERA
            if (auto rc = parse_rect(p, 0)) selective_erase_rect(*rc);
        } else if (d.intermediates == "#") { // XTPUSHSGR
            if (sgr_stack_.size() < 10) sgr_stack_.push_back(pen_);
        }
        break;
    case '}':
        if (d.intermediates == "'") column_scroll(param_or(p, 0, 1), false, cursor_.col.get()); // DECIC
        else if (d.intermediates == "#" && !sgr_stack_.empty()) { // XTPOPSGR
            pen_ = sgr_stack_.back();
            sgr_stack_.pop_back();
        }
        break;
    case '~':
        if (d.intermediates == "'") column_scroll(param_or(p, 0, 1), true, cursor_.col.get()); // DECDC
        break;
    case 'v':
        if (d.intermediates == "$") { // DECCRA: Pts;Pls;Pbs;Prs;Pps;Ptd;Pld;Ppd $ v
            if (auto rc = parse_rect(p, 0)) copy_rect(*rc, p);
        }
        break;
    case '|':
        if (d.intermediates == "#") { // XTREPORTSGR: the SGR common to a rect
            if (auto rc = parse_rect(p, 0)) reply(report_sgr(*rc));
        } else if (d.intermediates == "*") { // DECSNLS: lines per screen
            const int n = param_raw(p, 0, 0);
            if (n >= 1 && n <= 255 && n != size_.rows)
                request_resize(Extent{size_.cols, n});
        } else if (d.intermediates == "$" && decscl_level_ >= 3) { // DECSCPP: 80 / 132 columns
            const int n = param_raw(p, 0, 0);
            const int cols = (n == 0 || n == 80) ? 80 : n == 132 ? 132 : -1;
            if (cols > 0) {
                deccolm_ = cols == 132;
                if (cursor_.col.get() + 1 > cols) cursor_set(cursor_row_rel(), cols - 1);
                if (cols != size_.cols) request_resize(Extent{cols, size_.rows});
            }
        }
        break;
    case 'y': // DECRQCRA: CSI Pid;Pp;Pt;Pl;Pb;Pr * y  (xterm xtermCheckRect)
        if (d.intermediates == "#") { // XTCHECKSUM: select checksum extension bits
            checksum_ext_ = param_raw(p, 0, 0);
            break;
        }
        if (d.intermediates == "*") {
            // checksum_ext_ bits (xterm checksumExtension): 0 don't negate,
            // 1 omit attributes, 2 don't trim blanks, 3 skip undrawn cells,
            // 4 full Unicode values + combining marks. 0 = DEC VT520 behaviour.
            const bool positive = checksum_ext_ & 1, no_attrs = checksum_ext_ & 2;
            const int pid = param_raw(p, 0, 0);
            // Pp (page) is ignored; the rectangle is params 2..5 and follows
            // DECOM like every rectangle op.
            const std::span<const int> rp = p.size() > 2 ? p.subspan(2) : std::span<const int>{};
            int total = 0;
            if (auto rc = parse_rect(rp, 0)) {
                for (int row = rc->top; row <= rc->bottom; ++row) {
                    for (int col = rc->left; col <= rc->right; ++col) {
                        const Cell &c = at(Row{row}, Col{col});
                        if (c.spacer()) continue; // the right half of a wide glyph
                        const Attr a = c.pen.attr;
                        int ch = static_cast<int>(c.cp ? c.cp : U' ');
                        if (!no_attrs) {
                            if (has(a, Attr::DecProtect) || has(a, Attr::IsoProtect)) ch += 0x4;
                            if (has(a, Attr::Hidden)) ch += 0x8;
                            if (has(a, Attr::Underline)) ch += 0x10;
                            if (has(a, Attr::Reverse)) ch += 0x20;
                            if (has(a, Attr::Blink)) ch += 0x40;
                            if (has(a, Attr::Bold)) ch += 0x80;
                        }
                        total += ch;
                        if (checksum_ext_ & 16)
                            for (char32_t m : marks_of(c)) total += static_cast<int>(m);
                    }
                }
            }
            const auto chk = static_cast<std::uint16_t>(positive ? total : -total);
            char buf[32];
            std::snprintf(buf, sizeof buf, "\x1bP%d!~%04X\x1b\\", pid, chk);
            reply(buf);
        }
        break;
    case 'r':
        if (d.intermediates == "$") { // DECCARA: Pt;Pl;Pb;Pr;Ps... $ r
            if (auto rc = parse_rect(p, 0)) mark_rect(*rc, p.subspan(std::min<std::size_t>(4, p.size())), false);
        } else if (d.private_marker && d.marker == '?' && d.intermediates.empty()) {
            for (int m : p) xtrestore(m); // XTRESTORE
        } else if (!d.private_marker && d.intermediates.empty()) {
            set_scroll_region(param_raw(p, 0, 0), param_raw(p, 1, 0)); // DECSTBM
        }
        break;
    case 's':
        if (d.private_marker && d.marker == '?' && d.intermediates.empty()) {
            for (int m : p) xtsave(m); // XTSAVE
            break;
        }
        if (d.private_marker || !d.intermediates.empty()) break;
        if (lr_margins_) {
            // DECSLRM: CSI l ; r s -> set left/right margins (1-based).
            set_lr_margins(param_raw(p, 0, 0), param_raw(p, 1, 0));
        } else if (p.empty() || (p.size() == 1 && p[0] <= 0)) {
            save_cursor(); // SCOSC (only without params, as xterm)
        }
        break;
    case 'u':
        if (d.private_marker && (d.marker == '?' || d.marker == '>' || d.marker == '<' ||
                                 d.marker == '=')) {
            // Kitty keyboard protocol: CSI ? u (query), > u (push), < u (pop),
            // = u (set). The private marker distinguishes these from CSI u.
            kitty_keyboard(d);
        } else if (!d.private_marker && d.intermediates.empty()) {
            restore_cursor(); // SCORC
        }
        break;
    case 'h': // SM / DECSET
    case 'l': // RM / DECRST
        if (!d.intermediates.empty()) break;
        if (d.private_marker && d.marker == '?') {
            for (int m : p) set_private_mode(m, d.final == 'h');
        } else if (!d.private_marker) {
            for (int m : p) set_ansi_mode(m, d.final == 'h');
        }
        break;
    case 'c': // Device Attributes
        if (!d.intermediates.empty()) break;
        if (d.private_marker && d.marker == '>') {
            // DA2: VT520 (64) at level 5, VT420 (41) at 4, VT320 (24) at 3,
            // VT220 (1) at 2, as xterm's terminal_id; firmware = xterm patch.
            static constexpr int kId[] = {1, 1, 1, 24, 41, 64};
            if (param_raw(p, 0, 0) == 0)
                reply("\x1b[>" + std::to_string(kId[std::clamp(decscl_level_, 1, 5)]) + ";400;0c");
        } else if (d.private_marker && d.marker == '=') {
            // DA3: DECRPTUI unit id (site-defined; all zero like xterm)
            if (param_raw(p, 0, 0) == 0) reply("\x1bP!|00000000\x1b\\");
        } else if (!d.private_marker && param_raw(p, 0, 0) == 0) {
            // DA1: the operating level, then ONLY the extensions toe actually
            // implements (reporting one it lacks makes apps rely on it):
            //   1 132 columns   4 sixel graphics   6 selective erase   9 NRCS
            //   15 technical charset  17 terminal-state interrogation (DECRQSS etc.)
            //   18 windowing ext   21 horizontal scrolling (DECSLRM/DECIC/DECDC)
            //   22 ANSI colour   28 rectangular editing   52 OSC 52 clipboard
            // Not reported: 2 printer, 3 ReGIS, 8 UDK, 16/29 locator.
            std::string r = "\x1b[?" + std::to_string(60 + std::clamp(decscl_level_, 1, 5));
            if (decscl_level_ >= 2) r += ";1;4;6;9;15;22";
            if (decscl_level_ >= 3) r += ";17";
            if (decscl_level_ >= 4) r += ";18;21;28";
            r += ";52c";
            reply(r);
        }
        break;
    case 'n': { // DSR (CSI Ps n) / DECDSR (CSI ? Ps n), as xterm
        if (d.private_marker && d.marker == '>') { // XTMODKEYS reset (CSI > Pp n): Pp 4, modifyOtherKeys off
            if (p.empty() || param_raw(p, 0, 0) == 4) modify_other_keys_ = 0;
            break;
        }
        const bool dec = d.private_marker && d.marker == '?';
        if (d.private_marker && !dec) break;
        const std::string intro = dec ? "\x1b[?" : "\x1b[";
        switch (param_raw(p, 0, 0)) {
        case 5: reply(intro + "0n"); break; // operating status: OK
        case 6: { // CPR / DECXCPR: origin-relative in DECOM
            std::string r = "\x1b[" + std::string(dec ? "?" : "");
            r += std::to_string(cursor_row_rel() + 1) + ';' + std::to_string(cursor_col_rel() + 1);
            if (dec) r += ";1"; // page
            reply(r + 'R');
            break;
        }
        case 15: if (dec) reply("\x1b[?13n"); break;           // no printer
        case 25: if (dec) reply("\x1b[?20n"); break;           // UDKs unlocked
        case 26: if (dec) reply("\x1b[?27;1;0;0n"); break;     // keyboard: N. American, ready, LK201
        case 55: if (dec) reply("\x1b[?53n"); break;           // no locator
        case 56: if (dec) reply("\x1b[?57;0n"); break;         // locator type: unknown
        case 62: if (dec) reply("\x1b[0*{"); break;            // DECMSR: no macro space
        case 63: // DECCKSR: memory checksum
            if (dec) reply("\x1bP" + std::to_string(param_raw(p, 1, 0)) + "!~0000\x1b\\");
            break;
        case 75: if (dec) reply("\x1b[?70n"); break;           // data integrity: no errors
        case 85: if (dec) reply("\x1b[?83n"); break;           // multi-session: not configured
        case 996: // color-scheme query (contour/kitty/ghostty): 1 dark, 2 light
            if (dec) reply(dark_scheme() ? "\x1b[?997;1n" : "\x1b[?997;2n");
            known_dark_ = dark_scheme();
            break;
        default: break;
        }
        break;
    }
    case 't': {
        if (d.intermediates == "$") { // DECRARA: toggle SGR attrs in a rect
            if (auto rc = parse_rect(p, 0)) mark_rect(*rc, p.subspan(std::min<std::size_t>(4, p.size())), true);
            break;
        }
        if (d.private_marker && d.marker == '>') { // XTSMTITLE: title modes on
            for (int m : p) set_title_mode(m, true);
            break;
        }
        if (d.private_marker || !d.intermediates.empty()) break;
        window_op(p, d.omitted);
        break;
    }
    case 'T':
        if (d.private_marker && d.marker == '>') { // XTRMTITLE
            for (int m : p) set_title_mode(m, false);
        } else if (!d.private_marker && d.intermediates.empty()) {
            // xterm CASE_TRACK_MOUSE: a single non-zero parameter (or none)
            // is SD; a zero, or several, is highlight mouse tracking (not
            // done here) -- never a scroll
            if (p.size() > 1 || (!p.empty() && p[0] == 0 && (d.omitted & 1u) == 0)) break;
            scroll_down(param_or(p, 0, 1)); // SD
        }
        break;
    case 'q':
        if (d.private_marker && d.marker == '>') {
            if (param_raw(p, 0, 0) == 0) reply("\x1bP>|toe(0.1)\x1b\\"); // XTVERSION
        } else if (d.intermediates == "\"") { // DECSCA
            const int ps = param_raw(p, 0, 0);
            if (ps == 1) set_protect(Protect::dec, true);
            else if (ps == 0 || ps == 2) set_protect(Protect::dec, false);
        } else if (d.intermediates == " ") {
            // DECSCUSR: CSI Ps SP q -> set cursor shape + blink.
            //   0/1 blinking block, 2 steady block, 3 blinking underline,
            //   4 steady underline, 5 blinking bar, 6 steady bar.
            const int ps = param_raw(p, 0, 0);
            CursorStyle st;
            switch (ps) {
            case 0: case 1: st = {CursorShape::block, true}; break;
            case 2:         st = {CursorShape::block, false}; break;
            case 3:         st = {CursorShape::underline, true}; break;
            case 4:         st = {CursorShape::underline, false}; break;
            case 5:         st = {CursorShape::bar, true}; break;
            case 6:         st = {CursorShape::bar, false}; break;
            default:        st = {CursorShape::block, true}; break;
            }
            if (st != cursor_style_) {
                cursor_style_ = st;
                touch();
            }
        }
        break;
    case 'w':
        if (d.intermediates == "$" && !d.private_marker && decscl_level_ >= 3) {
            // DECRQPSR (xterm CASE_DECRQPSR): 1 = DECCIR cursor information,
            // 2 = DECTABSR tab stops. Byte-exact with xterm's unparseseq.
            const int ps = param_raw(p, 0, 0);
            if (ps == 1) {
                const Attr a = pen_.attr;
                const auto ch = [](int bits) { return static_cast<char>(0x40 | bits); };
                std::string r = "\x1bP1$u";
                r += std::to_string(cursor_.row.get() + 1) + ';' + std::to_string(cursor_.col.get() + 1) + ";1";
                r += ';';
                r += ch((has(a, Attr::Reverse) ? 8 : 0) | (has(a, Attr::Blink) ? 4 : 0) |
                        (has(a, Attr::Underline) ? 2 : 0) | (has(a, Attr::Bold) ? 1 : 0));
                r += ';';
                r += ch(protect_kind_ == Protect::dec ? 1 : 0);
                r += ';';
                r += ch((wrap_pending_ ? 8 : 0) | (origin_mode_ ? 1 : 0));
                r += ';';
                r += charset_use_g1_ ? "1;2" : "0;2"; // GL, GR (xterm's GR is G2)
                r += ';';
                r += ch(0); // no 96-character sets
                r += ';';
                r += charset_g0_ == Charset::DecGraphics ? '0' : 'B';
                r += charset_g1_ == Charset::DecGraphics ? '0' : 'B';
                r += "BB"; // G2, G3: ASCII (not designable in toe)
                reply(r + "\x1b\\");
            } else if (ps == 2) {
                std::string r = "\x1bP2$u";
                bool first = true;
                for (std::int32_t c = 0; c < size_.cols && c < static_cast<std::int32_t>(tab_stops_.size()); ++c) {
                    if (!tab_stops_[static_cast<std::size_t>(c)]) continue;
                    if (!first) r += '/';
                    r += std::to_string(c + 1);
                    first = false;
                }
                reply(r + "\x1b\\");
            }
        }
        break;
    case 'p':
        if (d.intermediates == "$") {
            report_mode(param_raw(p, 0, 0), d.private_marker); // DECRQM
        } else if (d.intermediates == "!") {
            soft_reset(); // DECSTR
        } else if (d.intermediates == "\"") { // DECSCL: CSI Pl ; Pc " p
            const int lvl = param_raw(p, 0, 0);
            if (lvl >= 61 && lvl <= 65) {
                soft_reset();
                decscl_level_ = lvl - 60;
            }
        }
        break;
    default: break; // unhandled
    }
}

// XTGETTCAP (DCS + q ...): the app asks for terminfo capabilities by hex-
// encoded name. We answer a small, high-value subset so shells stop probing.
void Screen::dcs(std::string_view prefix, std::string_view data) {
    // DECRQSS: DCS $ q <setting> ST  -> report the current value of a setting.
    // The request body is the setting's final byte(s), verbatim (not hex).
    if (prefix == "$q") {
        decrqss(data);
        return;
    }
    if (prefix != "+q") {
        return; // XTGETTCAP (+q) and DECRQSS ($q) are the answered DCS queries.
    }

    auto from_hex = [](std::string_view hex) {
        std::string out;
        for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
            auto nib = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return 0;
            };
            out.push_back(static_cast<char>((nib(hex[i]) << 4) | nib(hex[i + 1])));
        }
        return out;
    };
    auto to_hex = [](std::string_view s) {
        static const char *h = "0123456789ABCDEF";
        std::string out;
        for (char sc : s) {
            const unsigned char c = static_cast<unsigned char>(sc);
            out.push_back(h[c >> 4]);
            out.push_back(h[c & 0xF]);
        }
        return out;
    };

    // The payload is a ';'-separated list of hex-encoded capability names.
    std::size_t start = 0;
    while (start <= data.size()) {
        const std::size_t semi = data.find(';', start);
        std::string_view tok =
            data.substr(start, semi == std::string_view::npos ? std::string_view::npos
                                                              : semi - start);
        if (!tok.empty()) {
            const std::string name = from_hex(tok);
            // Known caps we can honestly answer. A boolean is answered
            // with its name alone (xterm's form); a string with =value.
            std::string value;
            bool known = true, boolean = false;
            if (name == "Co" || name == "colors") {
                value = "256"; // number of colours
            } else if (name == "TN" || name == "name") {
                value = "xterm-256color";
            } else if (name == "RGB") {
                value = "8/8/8"; // direct-colour depth
            } else if (name == "Tc" || name == "Su" || name == "XT" || name == "AX" || name == "bce") {
                boolean = true;   // truecolor, styled underlines (kitty), xterm title/OSC, default colours, BCE
            } else if (name == "Smulx") {
                value = "\x1b[4:%p1%dm";   // curly / dotted / dashed / double underline
            } else if (name == "Setulc") {
                value = "\x1b[58:2::%p1%{65536}%/%d:%p1%{256}%/%{255}%&%d:%p1%{255}%&%dm";   // underline colour
            } else if (name == "Ss") {
                value = "\x1b[%p1%d q";   // DECSCUSR
            } else if (name == "Se") {
                value = "\x1b[2 q";
            } else if (name == "Ms") {
                value = "\x1b]52;%p1%s;%p2%s\x07";   // OSC 52 clipboard
            } else if (name == "sitm") {
                value = "\x1b[3m";
            } else if (name == "ritm") {
                value = "\x1b[23m";
            } else if (name == "smxx") {
                value = "\x1b[9m";
            } else if (name == "rmxx") {
                value = "\x1b[29m";
            } else if (name == "BE") {
                value = "\x1b[?2004h";
            } else if (name == "BD") {
                value = "\x1b[?2004l";
            } else if (name == "PS") {
                value = "\x1b[200~";
            } else if (name == "PE") {
                value = "\x1b[201~";
            } else {
                known = false;
            }
            if (known) {
                // DCS 1 + r <name-hex> [= <value-hex>] ST
                std::string r = "\x1bP1+r";
                r += to_hex(name);
                if (!boolean) {
                    r += '=';
                    r += to_hex(value);
                }
                r += "\x1b\\";
                reply(r);
            } else {
                // DCS 0 + r <name-hex> ST  (unknown/invalid)
                std::string r = "\x1bP0+r";
                r += to_hex(name);
                r += "\x1b\\";
                reply(r);
            }
        }
        if (semi == std::string_view::npos) break;
        start = semi + 1;
    }
}

void Screen::decrqss(std::string_view req) {
    // DECRQSS (xterm do_dcs '$q'): DCS 1 $ r <setting> ST, or DCS 0 $ r ST.
    std::string body;
    bool valid = true;
    const auto with = [&](int v) { body = std::to_string(v) + std::string(req); };

    if (req == " q") { // DECSCUSR
        int ps = 1;
        switch (cursor_style_.shape) {
        case CursorShape::block:     ps = cursor_style_.blink ? 1 : 2; break;
        case CursorShape::underline: ps = cursor_style_.blink ? 3 : 4; break;
        case CursorShape::bar:       ps = cursor_style_.blink ? 5 : 6; break;
        }
        with(ps);
    } else if (req == "\"q") { // DECSCA
        with(protect_kind_ == Protect::dec && has(pen_.attr, Attr::DecProtect) ? 1 : 0);
    } else if (req == "\"p") { // DECSCL: level ; 7-bit controls
        body = std::to_string(60 + std::clamp(decscl_level_, 1, 5)) + ";1\"p";
    } else if (req == "r") { // DECSTBM
        body = std::to_string(scroll_top_ + 1) + ";" + std::to_string(scroll_bottom_ + 1) + "r";
    } else if (req == "s") { // DECSLRM
        body = std::to_string(scroll_left_ + 1) + ";" + std::to_string(scroll_right_ + 1) + "s";
    } else if (req == "m") { // SGR
        body = current_sgr() + "m";
    } else if (req == "t") { // DECSLPP: lines per page
        with(size_.rows);
    } else if (req == "$|") { // DECSCPP: columns per page
        with(deccolm_ ? 132 : 80);
    } else if (req == "*|") { // DECSNLS: lines per screen
        with(size_.rows);
    } else if (req == "*x") { // DECSACE
        with(decsace_);
    } else if (req == "$}") { // DECSASD: active status display = main
        with(0);
    } else if (req == "$~") { // DECSSDT: status line type = none
        with(0);
    } else {
        valid = false;
    }

    std::string r = valid ? "\x1bP1$r" : "\x1bP0$r";
    r += body;
    r += "\x1b\\";
    reply(r);
}

// Serialize the active pen as a ';'-joined SGR parameter list (no leading CSI,
// no trailing 'm') for DECRQSS 'm'. Always starts at 0 (reset) so the list is
// absolute, then adds each active attribute and non-default colour.
std::string Screen::current_sgr() const {
    std::string s = "0";
    const auto add = [&](std::string_view code) { s += ';'; s += code; };

    const Attr a = pen_.attr;
    if (has(a, Attr::Bold)) add("1");
    if (has(a, Attr::Faint)) add("2");
    if (has(a, Attr::Italic)) add("3");
    if (has(a, Attr::Underline)) add("4");
    if (has(a, Attr::Blink)) add("5");
    if (has(a, Attr::Reverse)) add("7");
    if (has(a, Attr::Hidden)) add("8");
    if (has(a, Attr::Strike)) add("9");
    if (has(a, Attr::Overline)) add("53");

    const auto add_color = [&](const Color &c, int base) {
        // base 30 = fg (38 extended), 40 = bg (48 extended).
        if (const auto idx = c.as<IndexedColor>()) {
            const int i = idx->index;
            if (i < 8) add(std::to_string(base + i));
            else if (i < 16) add(std::to_string(base + 60 + (i - 8))); // bright
            else { add(std::to_string(base + 8)); add("5"); add(std::to_string(i)); }
        } else if (const auto tc = c.as<TrueColor>()) {
            add(std::to_string(base + 8)); add("2");
            add(std::to_string(tc->rgb.r));
            add(std::to_string(tc->rgb.g));
            add(std::to_string(tc->rgb.b));
        }
        // DefaultColor emits nothing (the leading 0 already reset it).
    };
    add_color(pen_.fg, 30);
    add_color(pen_.bg, 40);
    return s;
}

void Screen::esc(const vt::EscDispatch &d) {
    if (d.intermediates.empty()) {
        switch (d.final) {
        case 'c': // RIS — reset to initial state (xterm ReallyReset(full)).
            // Back to the primary screen first; the alternate one is discarded.
            if (on_alt_) leave_alt_screen();
            alt_used_ = false;
            // Blank the visible grid, then drop the scrollback in a way that no
            // stale (e.g. BCE-coloured) cell can resurface when slots are later
            // recycled — see RowRing::reset_scrollback. This is O(rows+cap), NOT
            // a full arena zero-fill: a RIS-heavy stream (mixednasty emits 800k
            // RIS) must not do O(cap*cols) work per reset.
            for (std::int32_t r = 0; r < size_.rows; ++r) {
                ring_.mark_view_full(r);              // clear the FULL width, not just used_
                ring_.blank_view_row(r, Cell{});      // with the DEFAULT cell (resets the
                ring_.set_view_wrapped(r, false);     // ring's cached blank from any BCE colour)
            }
            ring_.reset_scrollback();
            log_.clear();
            scroll_offset_ = 0;
            cursor_ = Pos{};
            pen_ = Pen{};
            // The side tables are only reachable from cells, and every cell is
            // now blank, so drop them instead of leaking across a reset.
            marks_.clear();
            marks_at_.clear();
            grapheme_clusters_ = true;
            links_.clear();
            cur_link_ = 0;
            cur_link_key_.clear();
            hover_link_ = 0;
            wrap_pending_ = false;
            origin_mode_ = false;
            autowrap_ = true;
            reverse_wrap_ = reverse_wrap_ext_ = false;
            insert_mode_ = newline_mode_ = kam_ = srm_ = false;
            app_cursor_keys_ = app_keypad_ = false;
            bracketed_paste_ = false;
            paste_events_ = false;
            mouse_mode_ = MouseMode::off;
            mouse_encoding_ = 0;
            mouse_sgr_ = false;
            alt_scroll_ = false;
            cursor_shown_ = true;
            if (deccolm_ && allow_deccolm_ && size_.cols != 80) // xterm: back to 80 columns
                request_resize(Extent{80, size_.rows});
            deccolm_ = false;
            decscnm_ = false;
            decbkm_ = false;
            decsace_ = 0;
            protect_kind_ = Protect::off;
            title_hex_ = title_set_hex_ = title_utf8_ = false;
            title_stack_.clear();
            pointer_stack_[0].clear();   // OSC 22: a reset empties both shape stacks
            pointer_stack_[1].clear();
            ++pointer_version_;
            saved_modes_.clear();
            sgr_stack_.clear();
            saved_[0] = saved_[1] = SavedCursor{};
            reset_tab_stops();
            scroll_top_ = 0;
            scroll_bottom_ = size_.rows - 1;
            scroll_left_ = 0;
            scroll_right_ = size_.cols - 1;
            lr_margins_ = false;
            charset_g0_ = charset_g1_ = Charset::Ascii;
            charset_use_g1_ = false;
            sync_output_ = false; // never leave rendering frozen after a reset
            focus_events_ = false;
            passive_mouse_ = false;
            kitty_stack_[0].assign(1, 0); // reset kitty keyboard flags to base
            kitty_stack_[1].assign(1, 0);
            modify_other_keys_ = 0;
            cursor_style_ = {};        // reset cursor shape
            if (!color_edits_.empty()) reset_entire_palette();
            reset_line_attrs();
            if (!graphics_.empty() || graphics_.has_images()) graphics_.clear();
            if (!alt_graphics_.empty() || alt_graphics_.has_images()) alt_graphics_.clear();
            decsdm_ = false;
            graphics_.set_sixel_private_colors(true);
            alt_graphics_.set_sixel_private_colors(true);
            stamp_all();
            touch();
            return;
        case '7': save_cursor(); return;    // DECSC
        case '8': restore_cursor(); return; // DECRC
        case 'D': line_feed(); return;      // IND (index)
        case 'H': set_tab_stop(); return;   // HTS (set tab stop)
        case '=': app_keypad_ = true; return;  // DECKPAM (application keypad)
        case '>': app_keypad_ = false; return; // DECKPNM (normal keypad)
        case '6': // DECBI (xterm xtermColIndex toLeft): at the left margin, scroll
                  // the margin box right one column; otherwise CUB 1.
            if (decscl_level_ < 4) return;
            if (col_in_margins(cursor_.col.get()) && cursor_.col.get() == margin_left()) {
                column_scroll(1, false);
            } else {
                cursor_back(1);
            }
            return;
        case '9': // DECFI: at the right margin, scroll the box left; else CUF 1.
            if (decscl_level_ < 4) return;
            if (col_in_margins(cursor_.col.get()) && cursor_.col.get() == margin_right()) {
                column_scroll(1, true);
            } else {
                move_cursor_horiz(1);
            }
            return;
        case 'M': reverse_index(); return;  // RI
        case 'E': // NEL: index, then return
            line_feed();
            carriage_return();
            return;
        case 'V': set_protect(Protect::iso, true); return;   // SPA (8-bit 0x96)
        case 'Z': { // DECID: obsolete form of DA1 (xterm answers it as DA1)
            static constexpr int none[] = {0};
            vt::CsiDispatch da{};
            da.params = std::span<const int>(none, 0);
            da.final = 'c';
            csi(da);
            return;
        }
        case 'W': pen_.attr &= ~(Attr::DecProtect | Attr::IsoProtect); return; // EPA
        default: break;
        }
    }
    // Character-set designation: ESC ( <f> selects G0, ESC ) <f> selects G1.
    // '0' = DEC Special Graphics (line drawing), 'B'/'A'/'~' etc. = ASCII-ish.
    // This is how VT100-era and ncurses apps (tmux, dialog, mc) draw borders.
    if (d.intermediates.size() == 1 && (d.intermediates[0] == '(' || d.intermediates[0] == ')')) {
        const Charset cs = (d.final == '0') ? Charset::DecGraphics : Charset::Ascii;
        if (d.intermediates[0] == '(') charset_g0_ = cs;
        else charset_g1_ = cs;
        return;
    }
    // DEC line attributes + alignment test: ESC # <f>. These set a rendition on
    // the current row (double width/height) or run the DECALN self-test.
    if (d.intermediates.size() == 1 && d.intermediates[0] == '#') {
        const std::int32_t r = cursor_.row.get();
        switch (d.final) {
        case '3': set_line_attr(r, LineAttr::double_top); return;    // DECDHL top
        case '4': set_line_attr(r, LineAttr::double_bottom); return; // DECDHL bottom
        case '5': set_line_attr(r, LineAttr::normal); return;        // DECSWL single
        case '6': set_line_attr(r, LineAttr::double_width); return;  // DECDWL
        case '8': // DECALN (xterm): reset DECOM, margins, rendition and line
                  // sizes, home, then fill the screen with 'E'.
            origin_mode_ = false;
            wrap_pending_ = false;
            pen_ = Pen{};
            scroll_top_ = 0;
            scroll_bottom_ = size_.rows - 1;
            scroll_left_ = 0;
            scroll_right_ = size_.cols - 1;
            for (std::int32_t row = 0; row < size_.rows; ++row)
                for (std::int32_t col = 0; col < size_.cols; ++col)
                    at(Row{row}, Col{col}) = Cell{U'E', Pen{}, 1, 0, 0};
            reset_line_attrs();
            cursor_ = Pos{};
            stamp_all();
            touch();
            return;
        default: return;
        }
    }
}

Screen::LineAttr Screen::line_attr(std::int32_t vrow) const noexcept {
    // Viewport rows drawn from scrollback have no line attribute (normal).
    if (scroll_offset_ > 0) {
        const std::int32_t live_row = vrow - scroll_offset_;
        if (live_row < 0) return LineAttr::normal;
        vrow = live_row;
    }
    return grid_line_attr(vrow);
}

Screen::LineAttr Screen::grid_line_attr(std::int32_t row) const noexcept {
    if (row < 0 || row >= size_.rows || row >= ring_.rows()) return LineAttr::normal;
    return static_cast<LineAttr>(ring_.view_attr(row));
}

// DECDHL / DECSWL / DECDWL (xterm repaint_line): ignored while DECLRMM is
// on (DEC STD 070: double-size lines and left/right margins exclude each
// other). A line made double keeps the cursor in its visible half.
void Screen::set_line_attr(std::int32_t row, LineAttr a) {
    if (lr_margins_) return;
    if (row < 0 || row >= size_.rows) return;
    if (grid_line_attr(row) == a) return;
    ring_.set_view_attr(row, static_cast<std::uint8_t>(a));
    if (a != LineAttr::normal && row == cursor_.row.get())
        // xterm repaint_line: a cursor past half the width goes to it (cols / 2,
        // which on an even width is one past the line's last column: the
        // next glyph wraps)
        cursor_.col = Col{std::min(cursor_.col.get(), size_.cols / 2)};
    stamp(row);
    touch();
}

// Every row of the active buffer back to single width (xterm
// xterm_ResetDouble): RIS, DECALN, DECCOLM, DECLRMM set.
void Screen::reset_line_attrs() {
    for (std::int32_t r = 0; r < size_.rows && r < ring_.rows(); ++r) {
        if (ring_.view_attr(r) != 0) {
            ring_.set_view_attr(r, 0);
            stamp(r);
        }
    }
}

// --- SGR (Select Graphic Rendition) ---------------------------------------

void Screen::apply_sgr(std::span<const int> params, std::span<const std::uint8_t> sub) {
    // SGR resets the rendition, not the selective-erase attribute (DECSCA /
    // SPA live in the same attr word but are separate state).
    const auto reset_pen = [this] {
        const Attr keep = pen_.attr & (Attr::DecProtect | Attr::IsoProtect);
        pen_ = Pen{};
        pen_.attr = keep;
    };
    if (params.empty()) {
        reset_pen(); // ESC[m == ESC[0m == reset
        return;
    }
    for (std::size_t i = 0; i < params.size(); ++i) {
        const int c = params[i];
        switch (c) {
        case 0: reset_pen(); break;
        case 1: pen_.attr |= Attr::Bold; break;
        case 2: pen_.attr |= Attr::Faint; break;
        case 3: pen_.attr |= Attr::Italic; break;
        case 4:
            pen_.attr |= Attr::Underline;
            // SGR 4:N selects the underline style (4:1 single .. 4:5 dashed).
            // A bare 4 (no colon subparam) is a plain single underline.
            if (i + 1 < params.size() && i + 1 < sub.size() && sub[i + 1]) {
                switch (params[i + 1]) {
                case 0: pen_.attr &= ~Attr::Underline; pen_.underline = Underline::None; break;
                case 1: pen_.underline = Underline::Single; break;
                case 2: pen_.underline = Underline::Double; break;
                case 3: pen_.underline = Underline::Curly; break;
                case 4: pen_.underline = Underline::Dotted; break;
                case 5: pen_.underline = Underline::Dashed; break;
                default: pen_.underline = Underline::Single; break;
                }
                ++i; // consume the subparam
            } else {
                pen_.underline = Underline::Single;
            }
            break;
        case 5: pen_.attr |= Attr::Blink; break;
        case 6: pen_.attr |= Attr::Blink; break; // rapid blink -> blink
        case 7: pen_.attr |= Attr::Reverse; break;
        case 8: pen_.attr |= Attr::Hidden; break;
        case 9: pen_.attr |= Attr::Strike; break;
        case 21: // double underline
            pen_.attr |= Attr::Underline;
            pen_.underline = Underline::Double;
            break;
        case 53: pen_.attr |= Attr::Overline; break;
        case 22: pen_.attr &= ~(Attr::Bold | Attr::Faint); break;
        case 23: pen_.attr &= ~Attr::Italic; break;
        case 24: pen_.attr &= ~Attr::Underline; pen_.underline = Underline::None; break;
        case 25: pen_.attr &= ~Attr::Blink; break;
        case 27: pen_.attr &= ~Attr::Reverse; break;
        case 28: pen_.attr &= ~Attr::Hidden; break;
        case 29: pen_.attr &= ~Attr::Strike; break;
        case 55: pen_.attr &= ~Attr::Overline; break;
        case 39: pen_.fg = DefaultColor{}; break;
        case 49: pen_.bg = DefaultColor{}; break;
        default:
            if (c >= 30 && c <= 37) {
                pen_.fg = IndexedColor{static_cast<std::uint8_t>(c - 30)};
            } else if (c >= 40 && c <= 47) {
                pen_.bg = IndexedColor{static_cast<std::uint8_t>(c - 40)};
            } else if (c >= 90 && c <= 97) {
                pen_.fg = IndexedColor{static_cast<std::uint8_t>(c - 90 + 8)};
            } else if (c >= 100 && c <= 107) {
                pen_.bg = IndexedColor{static_cast<std::uint8_t>(c - 100 + 8)};
            } else if (c == 38 || c == 48 || c == 58) {
                // Extended colour: 38/48/58 with an indexed (5;n) or direct
                // (2;r;g;b) selector. 58 is the underline colour.
                //
                // Two wire forms, and they are NOT the same length:
                //   semicolon: 38;2;R;G;B        (legacy xterm)
                //   colon:     38:2::R:G:B       (ECMA-48; kitty, neovim, iTerm2)
                // The colon form carries an extra colour-space-id slot after
                // the 2, which is normally empty. Treating the two alike read
                // the colour one position early, so 38:2::1:2:3 came out as
                // rgb(0,1,2). `sub[k]` is non-zero when params[k] arrived as a
                // colon subparameter, which is how we tell them apart.
                Color *target = (c == 38) ? &pen_.fg : (c == 48) ? &pen_.bg : &pen_.underline_color;
                const auto is_sub = [&](std::size_t k) {
                    return k < sub.size() && sub[k] != 0;
                };
                // A colon-form sequence has its selector as a subparameter.
                const bool colon = is_sub(i + 1);
                // Colon form: the whole group is the run of subparameters
                // after the 38, so it is consumed even when it's malformed.
                std::size_t group_end = i + 1;
                if (colon)
                    while (group_end < params.size() && is_sub(group_end)) ++group_end;
                // The values must lie inside the group (colon) or the list.
                const std::size_t lim = colon ? group_end : params.size();
                // xterm ignores a colour with an out-of-range value (the
                // sub-sequence is consumed, the rest of the SGR still applies).
                const auto in_range = [](int v, int max) { return v >= 0 && v <= max; };
                if (i + 1 < params.size() && params[i + 1] == 5) {
                    // Indexed: 38;5;n or 38:5:n -- same shape either way.
                    if (i + 2 < lim) {
                        if (in_range(params[i + 2], 255))
                            *target = IndexedColor{static_cast<std::uint8_t>(params[i + 2])};
                        i += 2;
                    }
                } else if (i + 1 < params.size() && params[i + 1] == 2) {
                    // Direct colour. The colon form may carry a colour-space
                    // id: 2:R:G:B (3 values after the 2) or 2:CS:R:G:B (4),
                    // told apart by counting the group's subparameters.
                    std::size_t r = i + 2;
                    if (colon && group_end - (i + 2) >= 4) r = i + 3; // skip colour-space
                    if (r + 2 < lim) {
                        if (in_range(params[r], 255) && in_range(params[r + 1], 255) && in_range(params[r + 2], 255))
                            *target = TrueColor{Rgb{static_cast<std::uint8_t>(params[r]),
                                                    static_cast<std::uint8_t>(params[r + 1]),
                                                    static_cast<std::uint8_t>(params[r + 2])}};
                        i = r + 2;
                    }
                }
                if (colon && group_end > i + 1) i = group_end - 1; // skip the rest of the group
            } else if (c == 59) {
                pen_.underline_color = DefaultColor{}; // reset underline colour to fg
            }
            break;
        }
    }
}

// --- selection -------------------------------------------------------------

std::int64_t Screen::viewport_to_abs(std::int32_t vrow) const noexcept {
    // The visible window's top is scroll_offset_ rows above the live grid top.
    const std::int64_t live_top = static_cast<std::int64_t>(hist_rows());
    return live_top - scroll_offset_ + vrow;
}

const Cell *Screen::cell_at_abs(std::int64_t abs_row, std::int32_t col) const noexcept {
    if (col < 0 || col >= size_.cols) return nullptr;
    if (abs_row < 0 || abs_row >= total_rows()) return nullptr;
    const auto lr = static_cast<std::int64_t>(log_rows());
    if (abs_row < lr) return log_row(abs_row).cells.data() + col;
    return ring_.abs_row(static_cast<std::size_t>(abs_row - lr)) + col;
}

void Screen::selection_begin(AbsPos p, SelectMode mode) {
    sel_mode_ = mode;
    sel_anchor_ = p;
    sel_active_ = p;
    sel_grain_ = Grain::cell;
    sel_pivot_lo_ = p;
    sel_pivot_hi_ = p;
    touch();
}

void Screen::selection_extend(AbsPos p) {
    if (sel_mode_ == SelectMode::none) return;

    // Cell granularity (plain drag): the anchor stays put, the free end tracks
    // the pointer exactly.
    if (sel_grain_ == Grain::cell || sel_mode_ == SelectMode::block) {
        sel_active_ = p;
        touch();
        return;
    }

    // Word/line granularity (drag after a double/triple click): snap the span so
    // it always covers the ORIGINAL clicked word/line PLUS the word/line under
    // the pointer, whichever side the pointer is on. This is the iTerm2/kitty
    // feel where sweeping selects whole words at a time.
    std::pair<AbsPos, AbsPos> tgt =
        (sel_grain_ == Grain::word) ? word_bounds_at(p) : line_bounds_at(p.row);

    // Union the pivot span with the target span, then orient anchor/active so
    // the anchor is the edge farther from the pointer (keeps drag reversible).
    const bool forward = !(p < sel_pivot_lo_); // pointer at/after the pivot start
    if (forward) {
        sel_anchor_ = sel_pivot_lo_;
        sel_active_ = (sel_pivot_hi_ < tgt.second) ? tgt.second : sel_pivot_hi_;
    } else {
        sel_anchor_ = sel_pivot_hi_;
        sel_active_ = (tgt.first < sel_pivot_lo_) ? tgt.first : sel_pivot_lo_;
    }
    touch();
}

namespace {
// Character class for double-click word selection. State-of-the-art terminals
// treat a "word" as a maximal run of codepoints of the SAME class, so that a
// boundary falls between e.g. CJK text and ASCII punctuation, or between a
// number and a symbol — not "everything ≥ 0x80 is one blob".
enum class CharClass { space, word, wide, punct };

// Codepoints that glue a word together even though ASCII would call them
// punctuation — the path/URL/identifier set. Double-clicking a file path or a
// URL grabs the whole thing.
constexpr bool is_word_punct(char32_t cp) {
    switch (cp) {
    case U'_': case U'-': case U'.': case U'/': case U'~': case U':':
    case U'@': case U'+': case U'=': case U'%': case U'#':
        return true;
    default:
        return false;
    }
}

// True for CJK / fullwidth ideographic ranges where every glyph is its own
// "word" (double-click selects one character, matching native editors).
constexpr bool is_ideographic(char32_t cp) {
    return (cp >= 0x1100 && cp <= 0x115F) ||   // Hangul Jamo
           (cp >= 0x2E80 && cp <= 0x2FDF) ||   // CJK radicals / Kangxi
           (cp >= 0x3040 && cp <= 0x30FF) ||   // Hiragana + Katakana
           (cp >= 0x3400 && cp <= 0x4DBF) ||   // CJK Ext A
           (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK Unified
           (cp >= 0xAC00 && cp <= 0xD7A3) ||   // Hangul syllables
           (cp >= 0xF900 && cp <= 0xFAFF) ||   // CJK compatibility
           (cp >= 0xFF00 && cp <= 0xFF60) ||   // Fullwidth forms
           (cp >= 0x20000 && cp <= 0x3FFFD);   // CJK Ext B..
}

CharClass classify(char32_t cp, std::u32string_view extra) {
    if (cp == 0 || cp == U' ' || cp == U'\t' || cp == 0xA0) return CharClass::space;
    if (is_ideographic(cp)) return CharClass::wide;
    if ((cp >= U'0' && cp <= U'9') || (cp >= U'A' && cp <= U'Z') ||
        (cp >= U'a' && cp <= U'z') || is_word_punct(cp)) {
        return CharClass::word;
    }
    // User-configured joiners are word-class.
    if (extra.find(cp) != std::u32string_view::npos) return CharClass::word;
    // Remaining non-ASCII (accented letters, symbols in other scripts) count as
    // word too — they're overwhelmingly letters; ASCII punctuation stays punct.
    if (cp >= 0x80) return CharClass::word;
    return CharClass::punct;
}
} // namespace


void Screen::selection_word(AbsPos p) {
    const Cell *hit = cell_at_abs(p.row, p.col);
    if (!hit || classify(hit->cp, word_extra_) == CharClass::space) {
        // Not on a word: fall back to a single-cell character selection, but
        // still arm word-granularity drag so sweeping picks up whole words.
        selection_begin(p, SelectMode::character);
        sel_grain_ = Grain::word;
        return;
    }
    const auto [lo, hi] = word_bounds_at(p);
    sel_mode_ = SelectMode::character;
    sel_anchor_ = lo;
    sel_active_ = hi;
    sel_grain_ = Grain::word;
    sel_pivot_lo_ = lo;
    sel_pivot_hi_ = hi;
    touch();
}

void Screen::selection_line(AbsPos p) {
    const auto [lo, hi] = line_bounds_at(p.row);
    sel_mode_ = SelectMode::line;
    sel_anchor_ = lo;
    sel_active_ = hi;
    sel_grain_ = Grain::line;
    sel_pivot_lo_ = lo;
    sel_pivot_hi_ = hi;
    touch();
}

// Soft-wrap-aware word span. Walks left/right across the row, and — when the
// row is a soft-wrap continuation and the run reaches a physical edge — carries
// on into the adjacent physical row so a wrapped word or URL selects whole.
std::pair<Screen::AbsPos, Screen::AbsPos> Screen::word_bounds_at(AbsPos p) const noexcept {
    const Cell *hit = cell_at_abs(p.row, p.col);
    if (!hit) return {p, p};
    const CharClass want = classify(hit->cp, word_extra_);
    if (want == CharClass::space) return {p, p};

    // Each ideograph/fullwidth glyph is its own "word" (matches native editors
    // and CJK IME behaviour): select just the lead cell + its spacer.
    if (want == CharClass::wide) {
        AbsPos lo{p.row, p.col};
        // Land on the lead cell if the click hit a wide spacer.
        if (hit->width == 0 && lo.col > 0) --lo.col;
        AbsPos hi = lo;
        const Cell *sp = cell_at_abs(hi.row, hi.col + 1);
        if (sp && sp->width == 0 && sp->cp == U' ' && hi.col + 1 <= size_.cols - 1) ++hi.col;
        return {lo, hi};
    }

    auto same = [&](std::int64_t r, std::int32_t c) {
        const Cell *cc = cell_at_abs(r, c);
        // A wide glyph's trailing spacer (width 0, cp space) belongs to the
        // lead cell — treat it as continuing the same word, not a break.
        if (cc && cc->width == 0 && cc->cp == U' ') return true;
        return cc && classify(cc->cp, word_extra_) == want;
    };

    const std::int64_t total = total_rows();
    const std::int32_t last = size_.cols - 1;

    AbsPos lo{p.row, p.col};
    while (true) {
        if (lo.col > 0) {
            if (!same(lo.row, lo.col - 1)) break;
            --lo.col;
        } else if (lo.row > 0 && wrapped_abs(lo.row - 1)) {
            // Previous physical row soft-wrapped INTO this one: continue there.
            if (!same(lo.row - 1, last)) break;
            lo = AbsPos{lo.row - 1, last};
        } else {
            break;
        }
    }

    AbsPos hi{p.row, p.col};
    while (true) {
        if (hi.col < last) {
            if (!same(hi.row, hi.col + 1)) break;
            ++hi.col;
        } else if (hi.row + 1 < total &&
                   wrapped_abs(hi.row)) {
            // This row soft-wraps into the next: continue at its column 0.
            if (!same(hi.row + 1, 0)) break;
            hi = AbsPos{hi.row + 1, 0};
        } else {
            break;
        }
    }
    return {lo, hi};
}

// The full logical line: extend up while the previous row wrapped into this one
// and down while this row wraps into the next, so triple-click grabs a wrapped
// command line as one unit.
std::pair<Screen::AbsPos, Screen::AbsPos> Screen::line_bounds_at(std::int64_t abs_row) const noexcept {
    const std::int64_t total = total_rows();
    if (total == 0) return {AbsPos{abs_row, 0}, AbsPos{abs_row, size_.cols - 1}};
    std::int64_t top = abs_row, bot = abs_row;
    while (top > 0 && wrapped_abs(top - 1)) --top;
    while (bot + 1 < total && wrapped_abs(bot)) ++bot;
    return {AbsPos{top, 0}, AbsPos{bot, size_.cols - 1}};
}

void Screen::selection_clear() {
    if (sel_mode_ != SelectMode::none) {
        sel_mode_ = SelectMode::none;
        touch();
    }
}

std::pair<Screen::AbsPos, Screen::AbsPos> Screen::selection_span() const noexcept {
    AbsPos a = sel_anchor_, b = sel_active_;
    if (b < a) std::swap(a, b);
    return {a, b};
}

bool Screen::is_selected(std::int64_t abs_row, std::int32_t col) const noexcept {
    if (sel_mode_ == SelectMode::none) return false;
    const auto [a, b] = selection_span();

    if (sel_mode_ == SelectMode::line) {
        return abs_row >= a.row && abs_row <= b.row;
    }
    if (sel_mode_ == SelectMode::block) {
        const std::int32_t lo = std::min(a.col, b.col);
        const std::int32_t hi = std::max(a.col, b.col);
        return abs_row >= a.row && abs_row <= b.row && col >= lo && col <= hi;
    }
    // character mode: a contiguous run from a to b.
    if (abs_row < a.row || abs_row > b.row) return false;
    const std::int32_t start = (abs_row == a.row) ? a.col : 0;
    const std::int32_t end = (abs_row == b.row) ? b.col : size_.cols - 1;
    return col >= start && col <= end;
}

std::string Screen::selected_text() const {
    if (sel_mode_ == SelectMode::none) return {};
    const auto [a, b] = selection_span();
    std::string out;

    for (std::int64_t r = a.row; r <= b.row; ++r) {
        std::int32_t start = 0, end = size_.cols - 1;
        if (sel_mode_ == SelectMode::character) {
            if (r == a.row) start = a.col;
            if (r == b.row) end = b.col;
        } else if (sel_mode_ == SelectMode::block) {
            start = std::min(a.col, b.col);
            end = std::max(a.col, b.col);
        }

        // Collect the row, trimming trailing blanks for tidy copies.
        std::string line;
        for (std::int32_t c = start; c <= end && c < size_.cols; ++c) {
            const Cell *cell = cell_at_abs(r, c);
            // Skip the trailing spacer of a wide (CJK/emoji) glyph — its
            // codepoint is a placeholder space; the real glyph is in the lead
            // cell, so emitting the spacer would append a spurious space.
            if (cell && cell->width == 0 && cell->cp == U' ') continue;
            const char32_t cp = cell ? cell->cp : U' ';
            push_utf8(line, cp);
            if (cell)
                for (char32_t mk : marks_of(*cell)) push_utf8(line, mk);
        }
        // Trim trailing spaces on each line — but NOT when this row soft-wraps
        // into the next and we're copying through its right edge in character
        // mode: there the line logically continues, so trailing padding (if
        // any) is kept minimal and we suppress the newline below.
        const bool soft_wrap_join =
            sel_mode_ != SelectMode::block && r < b.row &&
            end >= size_.cols - 1 &&
            r >= 0 && r < total_rows() &&
            wrapped_abs(r);
        // Trim trailing blanks on a real (hard-terminated) line; a soft-wrapped
        // row keeps them — the space at the wrap point is a genuine word gap and
        // dropping it would glue two words together on paste.
        if (!soft_wrap_join)
            while (!line.empty() && line.back() == ' ') line.pop_back();
        out += line;
        // Emit a newline only at a REAL line break. A soft-wrapped row joins the
        // next with no separator, so a wrapped URL/command pastes as one line.
        if (r != b.row && !soft_wrap_join) out.push_back('\n');
    }
    return out;
}

std::int64_t Screen::total_rows() const noexcept {
    return static_cast<std::int64_t>(log_rows() + ring_.total());
}

// --- scrollback search -----------------------------------------------------
namespace {
char32_t lower_cp(char32_t c) {
    if (c >= U'A' && c <= U'Z') return c + 32;
    // Latin-1 supplement upper -> lower (covers accented Latin common in logs).
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    return c;
}
} // namespace

std::size_t Screen::search(std::string_view query, bool case_sensitive) {
    // Decode the UTF-8 query to codepoints (reuse the word-sep decoder shape).
    std::u32string q;
    for (std::size_t i = 0; i < query.size();) {
        const auto b0 = static_cast<unsigned char>(query[i]);
        char32_t cp = 0; int n = 1;
        if (b0 < 0x80) { cp = b0; n = 1; }
        else if ((b0 >> 5) == 0x6) { cp = b0 & 0x1F; n = 2; }
        else if ((b0 >> 4) == 0xE) { cp = b0 & 0x0F; n = 3; }
        else if ((b0 >> 3) == 0x1E) { cp = b0 & 0x07; n = 4; }
        else { ++i; continue; }
        if (i + static_cast<std::size_t>(n) > query.size()) break;
        bool ok = true;
        for (int k = 1; k < n; ++k) {
            const auto bc = static_cast<unsigned char>(query[i + static_cast<std::size_t>(k)]);
            if ((bc >> 6) != 0x2) { ok = false; break; }
            cp = (cp << 6) | (bc & 0x3F);
        }
        if (ok) q.push_back(case_sensitive ? cp : lower_cp(cp));
        i += static_cast<std::size_t>(n);
    }

    // Remember the current match's row so we can keep the cursor near it.
    const std::int64_t anchor_row =
        search_matches_.empty() ? viewport_to_abs(0)
                                : search_matches_[search_cur_].start.row;
    search_matches_.clear();
    search_query_ = q;
    search_case_ = case_sensitive;
    if (q.empty()) { search_cur_ = 0; touch(); return 0; }

    const std::int64_t total = total_rows();
    const std::int32_t cols = size_.cols;
    const std::size_t qn = q.size();
    // Linear scan. A match may not cross a row boundary (matches the visible
    // grid; soft-wrapped continuations are separate physical rows, which is the
    // pragmatic behaviour every terminal ships).
    for (std::int64_t r = 0; r < total; ++r) {
        for (std::int32_t c = 0; c + static_cast<std::int32_t>(qn) <= cols; ++c) {
            bool hit = true;
            for (std::size_t k = 0; k < qn; ++k) {
                const Cell *cell = cell_at_abs(r, c + static_cast<std::int32_t>(k));
                char32_t cc = cell ? cell->cp : U' ';
                if (!case_sensitive) cc = lower_cp(cc);
                if (cc != q[k]) { hit = false; break; }
            }
            if (hit) {
                search_matches_.push_back({AbsPos{r, c}, static_cast<std::int32_t>(qn)});
                c += static_cast<std::int32_t>(qn) - 1; // non-overlapping
            }
        }
    }

    // Pick the current match: the first at/after the anchor row, else the last.
    search_cur_ = 0;
    for (std::size_t i = 0; i < search_matches_.size(); ++i) {
        if (search_matches_[i].start.row >= anchor_row) { search_cur_ = i; break; }
        search_cur_ = i;
    }
    if (!search_matches_.empty()) scroll_to_abs_row(search_matches_[search_cur_].start.row);
    touch();
    return search_matches_.size();
}

void Screen::search_next() {
    if (search_matches_.empty()) return;
    search_cur_ = (search_cur_ + 1) % search_matches_.size();
    scroll_to_abs_row(search_matches_[search_cur_].start.row);
    touch();
}

void Screen::search_prev() {
    if (search_matches_.empty()) return;
    search_cur_ = (search_cur_ + search_matches_.size() - 1) % search_matches_.size();
    scroll_to_abs_row(search_matches_[search_cur_].start.row);
    touch();
}

void Screen::search_clear() {
    if (search_matches_.empty() && search_query_.empty()) return;
    search_matches_.clear();
    search_query_.clear();
    search_cur_ = 0;
    touch();
}

bool Screen::is_search_match(std::int64_t abs_row, std::int32_t col) const noexcept {
    for (const auto &m : search_matches_) {
        if (m.start.row != abs_row) continue;
        if (col >= m.start.col && col < m.start.col + m.len) return true;
    }
    return false;
}

bool Screen::is_current_search_match(std::int64_t abs_row, std::int32_t col) const noexcept {
    if (search_matches_.empty()) return false;
    const auto &m = search_matches_[search_cur_];
    return m.start.row == abs_row && col >= m.start.col && col < m.start.col + m.len;
}

std::string Screen::text_between_abs(std::int64_t row0, std::int64_t row1,
                                     std::int32_t col0) const {
    const std::int64_t total = total_rows();
    if (row0 < 0) row0 = 0;
    if (row1 > total) row1 = total;
    if (row1 <= row0) return {};

    std::string out;
    for (std::int64_t r = row0; r < row1; ++r) {
        const std::int32_t start = (r == row0) ? col0 : 0;
        std::string line;
        for (std::int32_t c = start; c < size_.cols; ++c) {
            const Cell *cell = cell_at_abs(r, c);
            // Skip the trailing spacer cell of a wide (CJK/emoji) glyph.
            if (cell && cell->width == 0 && cell->cp == U' ') continue;
            const char32_t cp = cell ? cell->cp : U' ';
            push_utf8(line, cp);
            if (cell)
                for (char32_t mk : marks_of(*cell)) push_utf8(line, mk);
        }
        while (!line.empty() && line.back() == ' ') line.pop_back();
        out += line;
        if (r + 1 < row1) out.push_back('\n');
    }
    // Trim trailing empty lines (unwritten output rows read as blanks).
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

// OSC 22 (kitty's pointer-shape spec): `=`/bare sets the top of the current
// screen's stack, `>` pushes, `<` pops, `?` queries. A list names fallbacks:
// the first shape the host knows is taken. An empty set resets to the
// terminal's own pointer. Stacks are capped (kitty: 16).
std::string Screen::pointer_osc(std::string_view p, bool (*known)(std::string_view)) {
    char op = '=';
    if (!p.empty() && (p[0] == '=' || p[0] == '>' || p[0] == '<' || p[0] == '?')) {
        op = p[0];
        p.remove_prefix(1);
    }
    auto& st = pointer_stack_[on_alt_ ? 1 : 0];
    std::vector<std::string_view> names;
    while (true) {
        const auto comma = p.find(',');
        names.push_back(p.substr(0, comma));
        if (comma == std::string_view::npos) break;
        p.remove_prefix(comma + 1);
    }
    const auto first_known = [&]() -> std::optional<std::string_view> {
        for (auto n : names)
            if (!n.empty() && (!known || known(n))) return n;
        return std::nullopt;
    };
    switch (op) {
    case '?': {
        std::string reply;
        for (auto n : names) {
            if (!reply.empty()) reply += ',';
            if (n == "__current__") reply += st.empty() || st.back().empty() ? std::string{"0"} : st.back();
            else if (n == "__default__") reply += "text";
            else if (n == "__grabbed__") reply += "default";
            else reply += !n.empty() && (!known || known(n)) ? '1' : '0';
        }
        return reply;
    }
    case '<':
        if (!st.empty()) { st.pop_back(); ++pointer_version_; }
        return {};
    case '>':
        if (const auto n = first_known()) {
            if (st.size() >= 16) st.erase(st.begin());
            st.emplace_back(*n);
            ++pointer_version_;
        }
        return {};
    default:
        if (names.size() == 1 && names[0].empty()) {   // OSC 22 ; ST: back to the terminal's own
            if (!st.empty()) { st.clear(); ++pointer_version_; }
        } else if (const auto n = first_known()) {
            if (st.empty()) st.emplace_back(*n);
            else st.back() = std::string{*n};
            ++pointer_version_;
        }
        return {};
    }
}

} // namespace toe::term
