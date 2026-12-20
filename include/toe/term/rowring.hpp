// SPDX-License-Identifier: MIT
//
// A unified, zero-copy row ring for the terminal grid + scrollback.
//
// The scrollback and the live grid share ONE contiguous cell arena, organised
// as a ring of fixed-width row slots. Scrolling a line off the top of the
// visible grid does NOT copy it anywhere — that row is already in the ring; it
// simply becomes scrollback, and the visible window slides down by one slot. A
// fresh blank row is claimed at the ring's tail (reusing the oldest slot's
// storage once the scrollback cap is reached). The result: a scroll is O(1)
// pointer arithmetic plus blanking ONE new row, with zero per-line memcpy of
// existing content. This is the difference between memory-bandwidth-bound
// scrolling (copying whole rows) and index-bound scrolling.
//
// Terminology:
//   * `rows`      — visible grid height.
//   * `scroll`    — max scrollback lines retained above the visible grid.
//   * a "slot"    — one physical row of `cols` cells in the arena.
//   * total(i)    — total live rows = scrollback lines + `rows`.
//   Logical addressing is by ABSOLUTE row: 0 = oldest scrollback line,
//   total-1 = the bottom visible line. The visible grid occupies the last
//   `rows` absolute rows.
//
// The ring never moves cell data on scroll; only `head_` and `count_` change.

#ifndef TOE_TERM_ROWRING_HPP
#define TOE_TERM_ROWRING_HPP

#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include "toe/core/target.hpp"

#if TOE_OS_LINUX
#include <sys/mman.h>
#define TOE_HUGE_ARENA 1
#else
#define TOE_HUGE_ARENA 0
#endif

#include "toe/term/cell.hpp"

namespace toe::term {

// Sizes computed from a grid's dimensions and a history cap. The Screen
// bounds both (kMaxCols, kMaxRows, kMaxHistory), so on a 64-bit target none
// of these can wrap; on a 32-bit one (or a host driving RowRing directly)
// they can, and a wrapped size allocates a small block that every later
// row index then runs past. So each is checked: a size that doesn't fit
// is std::bad_array_new_length, the allocator's own signal, never a wrap.
namespace ring_size {
[[nodiscard]] inline std::size_t mul(std::size_t a, std::size_t b) {
    if (b != 0 && a > std::numeric_limits<std::size_t>::max() / b) throw std::bad_array_new_length();
    return a * b;
}
[[nodiscard]] inline std::size_t add(std::size_t a, std::size_t b) {
    if (a > std::numeric_limits<std::size_t>::max() - b) throw std::bad_array_new_length();
    return a + b;
}
} // namespace ring_size

// The ring's cell storage: allocated in full, initialised lazily.
//
// A 10,000-line scrollback at 110 columns is ~20 MB of cells. Filling all of
// it in reset() -- once when the screen is built and AGAIN on every width
// change, since reflow resets the ring -- was ~5 ms each on a terminal's
// startup path, for history that is mostly never written. The OS hands out
// untouched pages for free, so only the prefix actually exposed is filled
// (RowRing::fill_to, in chunks ahead of high_water_): the same total work
// under a flood, none for scrollback nobody reaches.
class CellArena {
    static_assert(std::is_trivially_copyable_v<Cell> && std::is_trivially_destructible_v<Cell>,
                  "CellArena hands out raw storage: Cell must stay a plain value");
public:
    CellArena() = default;
    CellArena(const CellArena &o) {
        if (o.n_ == 0) return;
        p_ = std::allocator<Cell>{}.allocate(o.n_);
        n_ = cap_ = o.n_;
        std::uninitialized_copy(o.p_, o.p_ + o.init_, p_);
        init_ = o.init_;
    }
    CellArena(CellArena &&o) noexcept { swap(o); }
    CellArena &operator=(CellArena o) noexcept { swap(o); return *this; }
    ~CellArena() { release(); }
    void swap(CellArena &o) noexcept {
        std::swap(p_, o.p_);
        std::swap(n_, o.n_);
        std::swap(init_, o.init_);
        std::swap(cap_, o.cap_);
    }

    // `n` cells of storage with only the first `prefix` set to `fill`.
    //
    // The block is KEPT when it is big enough (and not wastefully so): a
    // width change asks for a slightly different size every column, and
    // freeing it each time handed back fresh pages that the reflow then
    // page-faulted in, 40 MB of them per column at 10k lines. Growth comes
    // with headroom so a widening drag reallocates once, not per column.
    void reset(std::size_t n, std::size_t prefix, const Cell &fill) {
        if (n > cap_ || n < cap_ / 2) {
            // (headroom, saturating: it is a wish, not a need). The new block
            // is had before the old one goes: a failed allocation leaves the
            // arena as it was.
            const std::size_t want = n + std::min(n / 8, std::numeric_limits<std::size_t>::max() - n);
            Cell *p = want != 0 ? allocate(want) : nullptr;
            release();
            p_ = p;
            cap_ = want;
        }
        n_ = n;
        init_ = 0;   // the old cells are stale, refilled on demand
        ensure(prefix, fill);
    }
    // Cells [0, upto) valid: the ones not yet initialised become `fill`.
    void ensure(std::size_t upto, const Cell &fill) noexcept {
        if (upto > n_) upto = n_;
        if (upto <= init_) return;
        std::uninitialized_fill(p_ + init_, p_ + upto, fill);
        init_ = upto;
    }
    // Cells [0, upto) count as valid WITHOUT a fill: the caller writes every
    // one of them before anything reads (Cell is trivially copyable).
    void claim(std::size_t upto) noexcept {
        static_assert(std::is_trivially_copyable_v<Cell>);
        if (upto > n_) upto = n_;
        if (upto > init_) init_ = upto;
    }
    [[nodiscard]] Cell *data() noexcept { return p_; }
    [[nodiscard]] const Cell *data() const noexcept { return p_; }

private:
    void release() noexcept {
        if (p_ != nullptr) deallocate(p_, cap_);
        p_ = nullptr;
        n_ = init_ = cap_ = 0;
    }
    // A scrollback's arena is tens of MB, filled as lines arrive: with 4 KB
    // pages a flood into a new screen takes a fault every 170 cells. Large
    // ones are mapped on a 2 MB boundary and offered as huge pages (Linux
    // THP), a fault per 2 MB; small ones come from the heap as before.
    static constexpr std::size_t kHuge = std::size_t{2} << 20;
    static Cell *allocate(std::size_t cells) {
        [[maybe_unused]] const std::size_t bytes = ring_size::mul(cells, sizeof(Cell));   // (checked: no overflow)
#if TOE_HUGE_ARENA
        // (len + kHuge can't wrap: bytes fits, and is far from SIZE_MAX
        // when the map succeeds at all; checked all the same)
        if (bytes >= 4 * kHuge && bytes <= std::numeric_limits<std::size_t>::max() - 2 * kHuge) {
            const std::size_t len = (bytes + kHuge - 1) / kHuge * kHuge;
            void *raw = ::mmap(nullptr, len + kHuge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (raw != MAP_FAILED) {
                auto at = (reinterpret_cast<std::uintptr_t>(raw) + kHuge - 1) & ~(kHuge - 1);
                const std::size_t head = at - reinterpret_cast<std::uintptr_t>(raw);
                if (head) ::munmap(raw, head);
                if (kHuge - head) ::munmap(reinterpret_cast<void *>(at + len), kHuge - head);
                ::madvise(reinterpret_cast<void *>(at), len, MADV_HUGEPAGE);
                return reinterpret_cast<Cell *>(at);
            }
        }
#endif
        return std::allocator<Cell>{}.allocate(cells);
    }
    static void deallocate(Cell *p, std::size_t cells) noexcept {
#if TOE_HUGE_ARENA
        const std::size_t bytes = cells * sizeof(Cell);   // (allocate checked it)
        if (bytes >= 4 * kHuge && bytes <= std::numeric_limits<std::size_t>::max() - 2 * kHuge) {
            ::munmap(p, (bytes + kHuge - 1) / kHuge * kHuge);
            return;
        }
#endif
        std::allocator<Cell>{}.deallocate(p, cells);
    }
    Cell *p_ = nullptr;
    std::size_t n_ = 0, init_ = 0, cap_ = 0;   // cap_: allocated cells (>= n_)
};

class RowRing {
public:
    // (Re)allocate for `rows` visible × `cols` wide, retaining up to `scroll`
    // scrollback lines. Starts with exactly `rows` live blank rows (no
    // scrollback yet); the scrollback slots are filled with `blank` as they
    // are first exposed (fill_to). `blank` is the fill cell.
    void reset(std::int32_t rows, std::int32_t cols, std::size_t scroll, const Cell &blank) {
        // Sizes first, then the arena: a size that doesn't fit, or memory
        // that isn't there, throws with the ring untouched.
        const std::int32_t nrows = rows < 0 ? 0 : rows, ncols = cols < 0 ? 0 : cols;
        const std::size_t cap = std::max<std::size_t>(ring_size::add(static_cast<std::size_t>(nrows), scroll), 1);
        arena_.reset(ring_size::mul(cap, static_cast<std::size_t>(ncols)),
                     static_cast<std::size_t>(nrows) * static_cast<std::size_t>(ncols), blank);
        ++history_seq_;
        perm_on_ = false;
        rows_ = nrows;
        cols_ = ncols;
        cap_slots_ = cap;
        blank_ = blank;
        fill_ = blank;
        blank_line_valid_ = false;
        blank_differs_ = false;
        filled_slots_ = std::min(static_cast<std::size_t>(rows_), cap_slots_);
        wrapped_.assign(cap_slots_, false);
        wide_.assign(cap_slots_, 0);
        attr_.assign(cap_slots_, 0);
        any_attr_ = false;
        used_.assign(cap_slots_, 0); // freshly-filled arena: every row all-blank
        head_ = 0;
        high_water_ = static_cast<std::size_t>(rows_); // reset exposes rows_ slots
        count_ = static_cast<std::size_t>(rows_); // the visible grid, no scrollback
    }

    [[nodiscard]] std::int32_t rows() const noexcept { return rows_; }

    /// (Re)allocate like reset(), but with `history` scrollback rows already
    /// live (capped at `scroll`): rows [0, history + rows) are addressable at
    /// once, uninitialised, for a caller that writes EVERY cell of each
    /// (a reflow). One pass instead of a scroll per row plus a blank fill per
    /// row it then overwrites. The caller sets used / wrapped per row.
    void reset_with_history(std::int32_t rows, std::int32_t cols, std::size_t scroll, std::size_t history,
                            const Cell &blank) {
        // reset()'s arena fill of the visible rows is skipped: every one of
        // [0, history + rows) is written by the caller. (It filled 10k-line
        // reflows' worth of rows_ x cols_ cells only to overwrite them.)
        const std::int32_t nrows = rows < 0 ? 0 : rows, ncols = cols < 0 ? 0 : cols;
        const std::size_t cap = std::max<std::size_t>(ring_size::add(static_cast<std::size_t>(nrows), scroll), 1);
        arena_.reset(ring_size::mul(cap, static_cast<std::size_t>(ncols)), 0, blank);
        ++history_seq_;
        perm_on_ = false;
        rows_ = nrows;
        cols_ = ncols;
        cap_slots_ = cap;
        blank_ = blank;
        fill_ = blank;
        blank_line_valid_ = false;
        blank_differs_ = false;
        wrapped_.assign(cap_slots_, false);
        wide_.assign(cap_slots_, 1);   // painted rows: unknown, assume wide
        attr_.assign(cap_slots_, 0);
        any_attr_ = false;
        used_.assign(cap_slots_, 0);
        head_ = 0;
        if (history > scroll) history = scroll;
        count_ = std::min(static_cast<std::size_t>(rows_) + history, cap_slots_);
        high_water_ = count_;
        filled_slots_ = count_;
        arena_.claim(count_ * static_cast<std::size_t>(cols_));
    }
    /// A row written whole by the caller: content out to `used`.
    void set_used_abs(std::size_t abs, std::size_t used) noexcept { used_[slot_of(abs)] = used; }
    /// How far row `abs` was ever written: every cell past it is the fill.
    [[nodiscard]] std::size_t used_abs(std::size_t abs) const noexcept {
        return std::min(used_[slot_of(abs)], static_cast<std::size_t>(cols_));
    }
    /// The arena's fill is a plain blank (what a hard line's trailing trim
    /// removes): then a row past its used_ high-water needs no scan.
    [[nodiscard]] bool fill_is_blank() const noexcept { return fill_.blank(); }
    [[nodiscard]] std::int32_t cols() const noexcept { return cols_; }
    // Scrollback line count (live rows above the visible grid).
    [[nodiscard]] std::size_t scrollback() const noexcept {
        return count_ - static_cast<std::size_t>(rows_);
    }
    [[nodiscard]] std::size_t total() const noexcept { return count_; }
    // Changes whenever ANY scrollback row's content or position can have
    // changed (a line pushed into history, a reset, a resize, a clear). The
    // scrollback is otherwise immutable, so a cache over history rows (a
    // minimap, a search index) stays valid while this holds still.
    [[nodiscard]] std::uint64_t history_seq() const noexcept { return history_seq_; }
    /// A ring rebuilt beside this one (a reflow builds the new grid in a spare
    /// ring, then swaps): continue THIS ring's sequence past `other`'s, so a
    /// cache keyed on history_seq never sees an old value again.
    void continue_history_seq(std::uint64_t other) noexcept { history_seq_ = std::max(history_seq_, other) + 1; }
    /// The arena (slot-major, `cols()` cells a slot) and its slot count: what
    /// a LineLog needs to reference rows in place once it is handed over.
    [[nodiscard]] const Cell *arena_data() const noexcept { return arena_.data(); }
    [[nodiscard]] std::size_t cap_slots() const noexcept { return cap_slots_; }
    /// Hand the arena over (frozen, to a LineLog); the ring must be reset
    /// before it is used again.
    [[nodiscard]] CellArena take_storage() noexcept {
        normalize();
        CellArena a;
        a.swap(arena_);
        filled_slots_ = 0;
        return a;
    }

    // Physical slot backing absolute row `abs` (0 = oldest). Ring arithmetic
    // WITHOUT a modulo: head_ and abs are each < cap_slots_, so head_+abs is
    // < 2*cap and one conditional subtract wraps it — far cheaper than the div
    // a `% cap_slots_` compiles to, and slot_of() is on EVERY cell read/write.
    // (This is the trick alacritty's Storage::compute_index uses.)
    [[nodiscard]] std::size_t slot_of(std::size_t abs) const noexcept {
        std::size_t s = head_ + abs;
        // A region scroll rotated the visible rows (rotate_region): visible
        // row r lives at ring offset perm_[r] past the view's base.
        if (perm_on_) [[unlikely]] {
            const std::size_t vb = count_ - static_cast<std::size_t>(rows_);
            if (abs >= vb) s = head_ + vb + perm_[abs - vb];
        }
        return s >= cap_slots_ ? s - cap_slots_ : s;
    }

    /// Put the visible rows back in ring order, if a region scroll rotated
    /// them (see rotate_region). Anything that moves rows between the view
    /// and the scrollback, reshapes the ring or reads its arena as physical
    /// rows calls this first; the cost (a row copy per displaced row) is paid
    /// once per switch from region scrolling to that, never per line.
    void normalize() noexcept {
        if (perm_on_) [[unlikely]] apply_perm();
    }
    // Pointer to the `cols` cells of absolute row `abs`.
    [[nodiscard]] Cell *abs_row(std::size_t abs) noexcept {
        return arena_.data() + slot_of(abs) * static_cast<std::size_t>(cols_);
    }
    [[nodiscard]] const Cell *abs_row(std::size_t abs) const noexcept {
        return arena_.data() + slot_of(abs) * static_cast<std::size_t>(cols_);
    }

    // The visible grid starts at this absolute row (= scrollback count).
    [[nodiscard]] std::size_t view_base() const noexcept {
        return count_ - static_cast<std::size_t>(rows_);
    }
    // Pointer to visible grid row `r` (0 = top of visible area).
    [[nodiscard]] Cell *view_row(std::int32_t r) noexcept {
        return abs_row(view_base() + static_cast<std::size_t>(r));
    }
    [[nodiscard]] const Cell *view_row(std::int32_t r) const noexcept {
        return abs_row(view_base() + static_cast<std::size_t>(r));
    }

    [[nodiscard]] bool wrapped_abs(std::size_t abs) const noexcept {
        return wrapped_[slot_of(abs)];
    }
    void set_wrapped_abs(std::size_t abs, bool w) noexcept { wrapped_[slot_of(abs)] = w; }
    /// May row `abs` hold a double-width glyph? (False is a promise.)
    [[nodiscard]] bool wide_abs(std::size_t abs) const noexcept { return wide_[slot_of(abs)] != 0; }
    void mark_view_wide(std::int32_t r) noexcept { wide_[slot_of(view_base() + static_cast<std::size_t>(r))] = 1; }
    void set_view_wide(std::int32_t r, bool w) noexcept { wide_[slot_of(view_base() + static_cast<std::size_t>(r))] = w; }

    /// The row's DEC line attribute (ESC # 3/4/5/6; 0 = single width). It is
    /// part of the row, as in xterm's LineData: it moves with the row through
    /// every scroll, IL/DL and region rotation, belongs to whichever buffer
    /// (primary / alternate) owns the ring, and a blanked row is single width
    /// again (xterm ScrnClearLines / ClearBufRows).
    [[nodiscard]] std::uint8_t attr_abs(std::size_t abs) const noexcept { return attr_[slot_of(abs)]; }
    [[nodiscard]] std::uint8_t view_attr(std::int32_t r) const noexcept {
        return attr_abs(view_base() + static_cast<std::size_t>(r));
    }
    void set_view_attr(std::int32_t r, std::uint8_t a) noexcept {
        attr_[slot_of(view_base() + static_cast<std::size_t>(r))] = a;
        if (a != 0) any_attr_ = true;
    }
    /// May any row hold a line attribute? (False is a promise; true stays
    /// until the ring is reset -- a fast path's one-bool test.)
    [[nodiscard]] bool any_attr() const noexcept { return any_attr_; }

    // View-relative wrapped accessors (0 = top of visible grid).
    [[nodiscard]] bool view_wrapped(std::int32_t r) const noexcept {
        return wrapped_abs(view_base() + static_cast<std::size_t>(r));
    }
    void set_view_wrapped(std::int32_t r, bool w) noexcept {
        set_wrapped_abs(view_base() + static_cast<std::size_t>(r), w);
    }

    // Blank a single visible-grid row (0 = top). Honours BCE via `blank`.
    void blank_view_row(std::int32_t r) noexcept {
        blank_row(view_base() + static_cast<std::size_t>(r));
    }
    void blank_view_row(std::int32_t r, const Cell &blank) noexcept {
        set_blank(blank);
        blank_row(view_base() + static_cast<std::size_t>(r));
    }

    // Blank columns [c0, c1) of visible row r with the current `blank` cell in
    // one bulk fill — the erase (ED/EL/ECH) fast path, replacing per-cell at()
    // loops. Extends used_ so a later blank_row still clears the full prefix.
    void blank_view_span(std::int32_t r, std::int32_t c0, std::int32_t c1,
                         const Cell &blank) noexcept {
        if (c0 < 0) c0 = 0;
        if (c1 > cols_) c1 = cols_;
        if (c1 <= c0) return;
        set_blank(blank);
        ensure_blank_line();
        Cell *row = view_row(r);
        std::memcpy(row + c0, blank_line_.data(),
                    static_cast<std::size_t>(c1 - c0) * sizeof(Cell));
        const std::size_t slot = slot_of(view_base() + static_cast<std::size_t>(r));
        if (static_cast<std::size_t>(c1) > used_[slot]) used_[slot] = static_cast<std::size_t>(c1);
    }

    // Rotate the visible rows [top,bottom] (inclusive, view-relative) so that
    // the row `k` steps down moves to `top`. Positive k scrolls the region UP
    // by k (content moves toward the top); the bottom k rows are left as-is for
    // the caller to blank. Physically moves cell contents + wrapped flags — the
    // ring has no per-region head, so region-local scrolls copy. This is the
    // cold path; full-screen scroll uses scroll_up_one (O(1)).
    void rotate_view_up(std::int32_t top, std::int32_t bottom, std::int32_t k) noexcept {
        rotate_region(top, bottom, k);
    }
    // Scroll region [top,bottom] DOWN by k: content moves toward the bottom;
    // the top k rows are left for the caller to blank.
    void rotate_view_down(std::int32_t top, std::int32_t bottom, std::int32_t k) noexcept {
        const std::int32_t span = bottom - top + 1;
        if (span <= 0) return;
        rotate_region(top, bottom, span - (k % span == 0 ? span : k % span));
    }

    // Scroll the WHOLE view up by one line: the top visible row becomes the
    // newest scrollback line (already in place — no copy), and a fresh blank
    // row appears at the bottom. When scrollback is at capacity the oldest slot
    // is recycled as the new blank row. `push_scrollback` controls whether the
    // evicted top row is kept (primary buffer) or discarded (alt screen).
    // Returns the absolute index of the newly blanked bottom row.
    std::size_t scroll_up_one(bool push_scrollback, const Cell &blank) noexcept {
        normalize();
        set_blank(blank);
        if (push_scrollback) ++history_seq_;
        if (push_scrollback && count_ < cap_slots_) {
            // Grow the scrollback by one: claim a fresh tail slot. Until the ring
            // has wrapped once (high_water_ tracks the furthest slot ever used),
            // that slot is still in its pristine post-reset blank state, so we
            // can skip re-blanking it entirely — the single biggest cost under a
            // newline flood. Only blank when the blank cell differs from the one
            // the arena was filled with, or the slot was previously written.
            const std::size_t newbot = count_; // absolute index of the new row
            ++count_;
            const std::size_t slot = slot_of(newbot);
            if (slot >= filled_slots_) [[unlikely]] fill_to(slot + 1);
            if (slot >= high_water_ && !blank_differs_from_fill()) {
                high_water_ = slot + 1;
                wrapped_[slot] = false; // arena is already blank here
                wide_[slot] = 0;
                attr_[slot] = 0;
            } else {
                blank_row(newbot);
            }
            return newbot;
        }
        // At capacity (or alt screen): recycle the oldest slot as the new bottom.
        // Advancing head_ drops the oldest scrollback line; count_ is unchanged,
        // so the view (last `rows`) shifts to include the recycled slot.
        head_ = head_ + 1 == cap_slots_ ? 0 : head_ + 1;
        const std::size_t newbot = count_ - 1; // last absolute row = new bottom
        blank_row(newbot);
        // The NEXT slot to be recycled (now at head_) was last touched a whole
        // scrollback ago: cold. Pull its written prefix toward the cache now,
        // so the next line's blank + write overlap the misses instead of
        // stalling on each one -- the dominant cost of output once the
        // scrollback is full.
        // A few rows ahead, not the next one: a cold row takes longer to
        // arrive than writing one line does, so asking just in time stalls.
        // A ring that fits in L2 (a mirror with no scrollback) is already
        // hot: prefetching it is pure overhead (7% of a flood, measured).
        if (cap_slots_ * static_cast<std::size_t>(cols_) * sizeof(Cell) > kCacheResident) {
            std::size_t ahead = head_ + kPrefetchAhead;
            while (ahead >= cap_slots_) ahead -= cap_slots_;  // (once, but for a ring of < 8 rows)
            prefetch_slot(ahead);
        }
        return newbot;
    }

    static constexpr std::size_t kCacheResident = std::size_t{1} << 20;
    static constexpr std::size_t kPrefetchAhead = 8;
    void prefetch_slot(std::size_t slot) const noexcept {
        // Short rows (a few cells: `yes`, short log lines) are one or two
        // lines the hardware prefetcher already handles; prefetching them is
        // pure overhead. Only a wide written prefix is worth it.
        const std::size_t used = used_[slot];
        if (used < 16) return;
        const auto *p = reinterpret_cast<const char *>(arena_.data() + slot * static_cast<std::size_t>(cols_));
        const std::size_t n = std::min(used + 1, static_cast<std::size_t>(cols_)) * sizeof(Cell);
        for (std::size_t off = 0; off < n; off += 128) toe::prefetch_for_write(p + off);
    }

    // Blank absolute row `abs` (bulk memcpy from a cached blank line).
    void blank_row(std::size_t abs) noexcept {
        Cell *dst = abs_row(abs);
        const std::size_t slot = slot_of(abs);
        // Only the prefix [0, used) can hold non-blank cells — terminal rows are
        // written left-to-right and never partially un-written, so everything
        // past the high-water column is already blank. Clearing just the prefix
        // turns a full-width row blank (the flood hot path) into a few-cell
        // memcpy. Falls back to a full clear when the blank cell differs from
        // the arena fill (BCE with a non-default background).
        ensure_blank_line();
        std::size_t n = used_[slot];
        if (blank_differs_from_fill()) n = static_cast<std::size_t>(cols_);
        if (n > static_cast<std::size_t>(cols_)) n = static_cast<std::size_t>(cols_);
        std::memcpy(dst, blank_line_.data(), n * sizeof(Cell));
        // The invariant every row operation keeps: cells past used_ ARE the
        // fill. A blank that differs from the fill (BCE: an erase with a
        // background colour) just wrote the whole width, so the row is full
        // -- recording 0 here left the colour behind on the next default
        // erase, which then cleared nothing (`clear` after a coloured app).
        used_[slot] = blank_differs_from_fill() ? static_cast<std::size_t>(cols_) : 0;
        wrapped_[slot] = false;
        wide_[slot] = 0;
        attr_[slot] = 0;
    }

    // Copy visible row `src` over visible row `dst`: cells, wrap flag and
    // used. Only the cells that can differ move -- [0, max(used src, used
    // dst)), since past its used each row is the fill -- so a region scroll
    // of sparse rows (`yes` in a tmux pane) copies a few cells per row
    // instead of the full width.
    void copy_view_row(std::int32_t dst, std::int32_t src) noexcept {
        const std::size_t vb = view_base();
        const std::size_t sd = slot_of(vb + static_cast<std::size_t>(dst));
        const std::size_t ss = slot_of(vb + static_cast<std::size_t>(src));
        const std::size_t n = std::min(std::max(used_[sd], used_[ss]), static_cast<std::size_t>(cols_));
        std::memcpy(abs_row(vb + static_cast<std::size_t>(dst)), abs_row(vb + static_cast<std::size_t>(src)),
                    n * sizeof(Cell));
        used_[sd] = used_[ss];
        wrapped_[sd] = wrapped_[ss];
        wide_[sd] = wide_[ss];
        attr_[sd] = attr_[ss];
    }

    // Record that visible row `r` has content out to (exclusive) column `endcol`,
    // so a later blank_row only has to clear that prefix. Called by the Screen
    // write path. Cheap monotonic max.
    void note_used(std::int32_t r, std::int32_t endcol) noexcept {
        const std::size_t slot = slot_of(view_base() + static_cast<std::size_t>(r));
        const std::size_t e = static_cast<std::size_t>(endcol < 0 ? 0 : endcol);
        if (e > used_[slot]) used_[slot] = e;
    }

    // Mark visible row `r` as fully dirty (used == cols): bulk-copy paths that
    // write a whole row without going through note_used call this so a later
    // blank_row clears the entire width.
    void mark_view_full(std::int32_t r) noexcept {
        used_[slot_of(view_base() + static_cast<std::size_t>(r))] =
            static_cast<std::size_t>(cols_);
    }

    // Drop all scrollback (used on RIS / alt-screen enter): keep only the
    // visible grid as the live rows.
    void clear_scrollback() noexcept {
        normalize();
        ++history_seq_;
        // Move the visible rows to the front conceptually by making them the
        // only live rows. Their slots stay put; we just forget the scrollback.
        head_ = view_base_slot();
        count_ = static_cast<std::size_t>(rows_);
    }

    // Forget the oldest `k` scrollback rows: they live elsewhere now (the
    // screen moved them into its line log). Their slots come back at the
    // tail, written: high_water_ (a SLOT bound, meaningful only while the
    // ring fills from slot 0 in order) can no longer vouch for any slot, so
    // each is blanked as scroll_up_one claims it -- its used_ prefix only.
    void drop_oldest(std::size_t k) noexcept {
        normalize();
        k = std::min(k, scrollback());
        if (k == 0) return;
        ++history_seq_;
        head_ += k;
        if (head_ >= cap_slots_) head_ -= cap_slots_;
        count_ -= k;
        high_water_ = cap_slots_;
    }

    // RIS: drop the scrollback AND guarantee no stale cell can resurface. The
    // plain clear_scrollback only moves pointers, leaving old (possibly BCE-
    // coloured) cells physically in slots that a later scroll will recycle. Two
    // things then leak that stale colour: (1) the recycle fast path trusts
    // `slot >= high_water_` as pristine `fill_`, and (2) blank_row only clears
    // each slot's `used_` prefix, so colour past a now-smaller used_ survives.
    // Fix both cheaply: force high_water_ to the whole arena (so every recycle
    // takes the blank_row path, never the pristine fast path) and set every
    // slot's used_ to full width (so blank_row clears the ENTIRE row). This is
    // O(cap_slots) integer writes — NOT the O(cap_slots * cols) arena zero-fill a
    // full reset() does, which made a RIS-heavy stream (mixednasty: 800k RIS)
    // pathologically slow.
    void reset_scrollback() noexcept {
        clear_scrollback();
        high_water_ = cap_slots_;                 // no slot is trusted pristine
        std::fill(used_.begin(), used_.end(),     // blank_row will clear full width
                  static_cast<std::size_t>(cols_));
    }

    // Resize to `new_rows` x `new_cols`, preserving as much content as possible.
    // Rows are copied in absolute order (oldest scrollback first) into a fresh
    // linear arena, cropped/blank-padded to new_cols. The last `new_rows` rows
    // become the visible grid; the rest stay as scrollback (capped by `scroll`).
    // Used for non-reflow resizes (alt screen, or height-only changes).
    // Returns how many of the oldest rows were dropped (row `abs` is now
    // `abs - dropped`): what a caller needs to move what rides on the rows.
    std::size_t resize_keep(std::int32_t new_rows, std::int32_t new_cols, std::size_t scroll,
                            const Cell &blank) {
        normalize();
        ++history_seq_;
        new_rows = new_rows < 0 ? 0 : new_rows;
        new_cols = new_cols < 0 ? 0 : new_cols;
        const std::size_t old_total = count_;
        const std::int32_t copy_cols = std::min(cols_, new_cols);
        // Snapshot existing rows (absolute order) into ONE flat buffer laid out
        // at the NEW width — crop/blank-pad per row — plus a parallel wrapped[].
        // A single allocation instead of one std::vector per row (the height-
        // only resize used to churn ~old_total heap allocs). Reused across calls.
        const std::size_t ncols = static_cast<std::size_t>(new_cols);
        // Each row's written prefix carries over when the fill does: past it
        // every cell is the old fill, which is the new one (else: assume full).
        const bool same_fill = fill_ == blank;
        // The new geometry, sized and checked before anything is touched.
        const std::size_t new_cap = std::max<std::size_t>(ring_size::add(static_cast<std::size_t>(new_rows), scroll), 1);
        const std::size_t new_cells = ring_size::mul(new_cap, ncols);
        // Only the rows that survive are snapshotted: the newest new_cap.
        const std::size_t drop = old_total > new_cap ? old_total - new_cap : 0;
        const std::size_t kept = old_total - drop;
        keep_scratch_.assign(ring_size::mul(kept, ncols), blank);
        keep_wrapped_.assign(kept, false);
        keep_used_.assign(kept, ncols);
        keep_wide_.assign(kept, 1);
        keep_attr_.assign(kept, 0);
        for (std::size_t k = 0; k < kept; ++k) {
            const std::size_t i = drop + k;
            Cell *dst = keep_scratch_.data() + k * ncols;
            const Cell *src = abs_row(i);
            for (std::int32_t c = 0; c < copy_cols; ++c) dst[static_cast<std::size_t>(c)] = src[c];
            // A width change can leave a wide glyph's lead without its
            // spacer: cut off by a narrower row, or a lead that sat alone on
            // the old last column with columns after it now. Half a glyph
            // can't be drawn: it goes. (Same width: nothing moved.)
            if (new_cols != cols_ && copy_cols > 0 &&
                dst[static_cast<std::size_t>(copy_cols - 1)].width == 2)
                dst[static_cast<std::size_t>(copy_cols - 1)] = blank;
            keep_wrapped_[k] = wrapped_abs(i);
            if (same_fill) keep_used_[k] = std::min(used_abs(i), ncols);
            keep_wide_[k] = wide_[slot_of(i)];
            keep_attr_[k] = attr_[slot_of(i)];
        }
        const std::size_t live_from_saved = std::min(kept, static_cast<std::size_t>(new_rows));
        const std::size_t sb = kept - live_from_saved;
        const std::size_t new_count = sb + static_cast<std::size_t>(new_rows);
        // Every live row must be valid (the ones not restored below are
        // blank); the rest of the scrollback fills as it is exposed. (Its
        // old cells are in the snapshot: the arena can be reused or replaced.)
        arena_.reset(new_cells, std::min(new_count, new_cap) * ncols, blank);
        // Now the ring takes the new geometry.
        rows_ = new_rows;
        cols_ = new_cols;
        cap_slots_ = new_cap;
        blank_ = blank;
        fill_ = blank;
        blank_line_valid_ = false;
        blank_differs_ = false;
        count_ = new_count;
        filled_slots_ = std::min(count_, cap_slots_);
        wrapped_.assign(cap_slots_, false);
        wide_.assign(cap_slots_, 1);
        attr_.assign(cap_slots_, 0);
        any_attr_ = false;
        used_.assign(cap_slots_, 0);
        blank_line_.clear();
        head_ = 0;
        for (std::size_t i = 0; i < kept; ++i) {
            Cell *dst = abs_row(i);
            const Cell *src = keep_scratch_.data() + i * ncols;
            std::memcpy(dst, src, static_cast<std::size_t>(cols_) * sizeof(Cell));
            set_wrapped_abs(i, keep_wrapped_[i]);
            used_[slot_of(i)] = keep_used_[i];
            wide_[slot_of(i)] = keep_wide_[i];
            attr_[slot_of(i)] = keep_attr_[i];
            if (keep_attr_[i] != 0) any_attr_ = true;
        }
        high_water_ = kept;
        return drop;
    }

    [[nodiscard]] const Cell &blank_cell() const noexcept { return blank_; }
    /// What unwritten cells hold (resize_keep with it keeps each row's used).
    [[nodiscard]] const Cell &fill_cell() const noexcept { return fill_; }

private:
    [[nodiscard]] std::size_t view_base_slot() const noexcept { return slot_of(view_base()); }

    // Initialise the arena out to at least `slots` slots, in chunks so a
    // flood pays one bulk fill per kFillChunk lines instead of a branchy
    // per-line one. Cold: once every kFillChunk new scrollback lines, and
    // never again once the ring has been filled.
    static constexpr std::size_t kFillChunk = 512;
    TOE_COLD void fill_to(std::size_t slots) noexcept {
        std::size_t to = std::max(slots, filled_slots_ + kFillChunk);
        if (to > cap_slots_) to = cap_slots_;
        arena_.ensure(to * static_cast<std::size_t>(cols_), fill_);
        filled_slots_ = to;
    }

    // Left-rotate visible rows [top,bottom] (inclusive) by k. std::rotate
    // semantics: the row originally at top+k ends up at top. No cell moves:
    // the rows' ring offsets rotate in perm_ (slot_of reads it), so a region
    // scroll is O(span) integers, as foot's row-pointer array makes it --
    // the copy it replaced (O(span x used)) was ~270 ns a line in a 50-row
    // region, most of a `yes` flood under a status bar or in a tmux pane.
    void rotate_region(std::int32_t top, std::int32_t bottom, std::int32_t k) noexcept {
        if (top < 0) top = 0;
        if (bottom > rows_ - 1) bottom = rows_ - 1;
        const std::int32_t span = bottom - top + 1;
        if (span <= 1) return;
        k %= span;
        if (k < 0) k += span;
        if (k == 0) return;
        if (!perm_on_) {
            perm_.resize(static_cast<std::size_t>(rows_));
            for (std::size_t r = 0; r < perm_.size(); ++r) perm_[r] = static_cast<std::uint32_t>(r);
            perm_on_ = true;
        }
        std::rotate(perm_.begin() + top, perm_.begin() + top + k, perm_.begin() + bottom + 1);
    }

    // The rows rotate_region moved go back to their ring positions: offset
    // r receives the row perm_[r] points at, cycle by cycle through one
    // scratch row. Cells, used_, wrapped_, wide_ and attr_ travel together.
    TOE_COLD void apply_perm() noexcept {
        perm_on_ = false;   // from here slot_of is plain ring order
        const std::size_t vb = view_base();
        const std::size_t R = perm_.size();
        const std::size_t width = static_cast<std::size_t>(cols_);
        if (scratch_.size() < width) scratch_.resize(width);
        perm_done_.assign(R, false);
        for (std::size_t r = 0; r < R; ++r) {
            if (perm_done_[r] || perm_[r] == r) { perm_done_[r] = true; continue; }
            const std::size_t s0 = slot_of(vb + r);
            std::memcpy(scratch_.data(), abs_row(vb + r), width * sizeof(Cell));
            const bool w0 = wrapped_[s0];
            const std::uint8_t wd0 = wide_[s0];
            const std::uint8_t a0 = attr_[s0];
            const std::size_t u0 = used_[s0];
            std::size_t i = r;
            for (;;) {
                perm_done_[i] = true;
                const std::size_t j = perm_[i];
                const std::size_t si = slot_of(vb + i);
                if (j == r) {
                    std::memcpy(abs_row(vb + i), scratch_.data(), width * sizeof(Cell));
                    wrapped_[si] = w0; wide_[si] = wd0; attr_[si] = a0; used_[si] = u0;
                    break;
                }
                const std::size_t sj = slot_of(vb + j);
                std::memcpy(abs_row(vb + i), abs_row(vb + j), width * sizeof(Cell));
                wrapped_[si] = wrapped_[sj]; wide_[si] = wide_[sj]; attr_[si] = attr_[sj]; used_[si] = used_[sj];
                i = j;
            }
        }
    }

    void ensure_blank_line() {
        if (!blank_line_valid_ || static_cast<std::int32_t>(blank_line_.size()) != cols_) {
            blank_line_.assign(static_cast<std::size_t>(cols_), blank_);
            blank_line_valid_ = true;
        }
    }

    // True when the current blank cell (BCE-coloured) differs from the fill the
    // arena was assign()ed with, so a pristine slot is NOT already the right
    // blank and must be memcpy-blanked. Compares by value (Cell::operator==) so
    // struct padding bytes never cause a spurious mismatch.
    [[nodiscard]] bool blank_differs_from_fill() const noexcept {
        return blank_differs_;
    }

    // Set the fill/blank cell, invalidating the cached blank line if it changed.
    // Called once per scrolled line; Pen== is a handful of integer compares
    // (no variant dispatch), so this is cheap. Not a memcmp: a freshly built
    // blank cell's padding bytes are unspecified.
    void set_blank(const Cell &b) noexcept {
        if (blank_ == b) return;
        blank_ = b;
        blank_line_valid_ = false;
        blank_differs_ = !(blank_ == fill_);
    }

    CellArena arena_{};                // cap_slots_ * cols_ cells (the ring); [0, filled_slots_) initialised
    std::size_t filled_slots_ = 0;     // slots whose cells are valid (>= every slot ever live)
    std::vector<bool> wrapped_{};      // per-slot soft-wrap flag
    std::vector<std::uint8_t> wide_{};         // per-slot: may hold a width-2 glyph (set by the only writer of one)
    std::vector<std::uint8_t> attr_{};         // per-slot DEC line attribute (Screen::LineAttr)
    bool any_attr_ = false;                    // see any_attr()
    std::vector<std::size_t> used_{};  // per-slot high-water column (dirty prefix)
    std::vector<Cell> blank_line_{};   // cached blank row for fast blanking
    std::vector<Cell> scratch_{};      // reusable scratch row for apply_perm
    // Visible row r lives at ring offset perm_[r] past the view's base while
    // perm_on_ (a region scroll rotated it; see rotate_region / slot_of).
    std::vector<std::uint32_t> perm_{};
    std::vector<bool> perm_done_{};
    bool perm_on_ = false;
    bool blank_line_valid_ = false;    // is blank_line_ current for blank_?
    bool blank_differs_ = false;       // !(blank_ == fill_), kept by set_blank / reset
    Cell blank_{};
    Cell fill_{};                      // cell the arena was assign()ed with
    std::size_t high_water_ = 0;       // # of slots ever exposed (pristine above)
    std::size_t cap_slots_ = 0;        // rows + scrollback capacity
    std::int32_t rows_ = 0, cols_ = 0;
    std::size_t head_ = 0;             // slot of absolute row 0 (oldest)
    std::size_t count_ = 0;            // total live rows (scrollback + visible)
    std::uint64_t history_seq_ = 0;    // see history_seq()
    // Reusable flat snapshot for resize_keep (one alloc, not one per row).
    std::vector<Cell> keep_scratch_{};
    std::vector<bool> keep_wrapped_{};
    std::vector<std::size_t> keep_used_{};
    std::vector<std::uint8_t> keep_wide_{};
    std::vector<std::uint8_t> keep_attr_{};
};

} // namespace toe::term

#endif // TOE_TERM_ROWRING_HPP
