// SPDX-License-Identifier: LGPL-2.0-or-later
//
// toe::term::LineLog -- scrollback as LOGICAL lines, physical rows a view.
//
// A grid of fixed-width rows ties every history cell to one width, so a
// column change re-wraps and moves all of them: O(history cells) -- ~25 MB
// for a 10k-line scrollback, every resize step. But history is immutable
// once it scrolls off the screen. So here it is held as logical lines (soft-
// wrapped runs joined, trailing blanks trimmed) and "row k at width W" is
// answered from an index over the lines:
//
//     start[i] = rows of lines before i at W     (prefix sums, one pass)
//     row k    = line upper_bound(start, k) - 1, its row k - start[i]
//
// A width change touches no cell: one pass reading each line's row-boundary
// cells (a double-width glyph never splits across rows, so boundaries are
// walked, O(rows)), and a renderer reads only the rows it shows. Resize is
// O(screen + rows), never O(history cells).
//
// ZERO-COPY in: when the terminal resizes, the rows that scrolled into the
// row ring since the last resize are not copied here -- the ring's arena is
// FROZEN (shared, immutable) and each line references its rows in place
// (row-major, stride = the old width). Only a line that cannot be expressed
// that way (wide-glyph padding mid-line, or one joining two arenas) is
// copied into the log's own arena.
//
// PACKED lines: a Cell is 24 bytes, but almost every history line is plain
// text (one byte a glyph, no marks, no wide glyph) in a few styles. Such a
// line is held as a byte a cell (bytes_) plus style runs (runs_: a count, a
// palette index for the pen, the link) -- ~1 byte a cell, not 24, so a 10k-
// line scrollback is a megabyte, not fifteen. Any other line stays raw
// cells (cells_). Reads synthesise the same Cell by value, so nothing above
// can tell the two apart; an open line extended at the arenas' end appends
// in place (O(appended)), whichever way it is held.
//
// Exactness: every row reads back as re-wrapping its line would paint it
// (take cells, Cell{} padding, soft flag on all rows but a closed line's
// last). tests/reflow_oracle_test.cpp pins Screen bit for bit against the
// grid-based reference.

#ifndef TOE_TERM_LINELOG_HPP
#define TOE_TERM_LINELOG_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "toe/term/cell.hpp"
#include "toe/term/rowring.hpp"

namespace toe::term {

class LineLog {
public:
    /// A row ring's arena, frozen: immutable, shared by the lines on it.
    struct Frozen {
        const Cell *data = nullptr;   // the arena's cells (valid from the start; owned below once handed over)
        CellArena owner;
        std::size_t cap = 1;
        std::int32_t cols = 0;
    };
    using FrozenPtr = std::shared_ptr<const Frozen>;

    /// The take of the row starting at `at` of a `len`-cell line at width
    /// `w`: w cells, one fewer if that would split a double-width glyph.
    template <class At>
    static std::uint32_t take_at(At cell, std::uint32_t len, std::uint32_t at, std::int32_t w) noexcept {
        std::uint32_t take = std::min<std::uint32_t>(static_cast<std::uint32_t>(std::max(w, 1)), len - at);
        if (take > 1 && cell(at + take - 1).width == 2) --take;
        if (take == 0) take = std::min<std::uint32_t>(1u, len - at);
        return take;
    }

    // ── building ────────────────────────────────────────────────────────────

    /// Room for `cells` more cells and `lines` more lines, up front (a host
    /// loading a whole history at once: one allocation, not a doubling's).
    void reserve(std::size_t cells, std::size_t lines) {
        cells_.reserve(cells_.size() + cells);
        lines_.reserve(lines_.size() + lines);
        start_.reserve(start_.size() + lines);
    }
    /// A line written in place, for a loader: grow() gives room for `n` more
    /// cells at the end of the log's own (call it once a piece), shrink()
    /// takes back the last `n`, push_grown() makes the last `len` grown
    /// cells a line. Nothing is copied twice. (The pointer is good until the
    /// next grow.)
    [[nodiscard]] Cell *grow(std::size_t n) {
        const std::size_t at = cells_.size();
        cells_.resize(at + n);
        return cells_.data() + at;
    }
    void shrink(std::size_t n) { cells_.resize(cells_.size() - std::min(n, cells_.size())); }
    [[nodiscard]] Cell *grown_end() noexcept { return cells_.data() + cells_.size(); }
    std::uint64_t push_grown(std::uint32_t len, bool open, bool wide = true) {
        Line ln;
        ln.off = base_ + cells_.size() - len;
        ln.len = len;
        ln.wide = wide;
        return push_line(std::move(ln), open);
    }

    /// Append a new line of copied cells. Returns its id. `wide`: it may
    /// hold a double-width glyph (rows may then end a column early: walked);
    /// false promises it holds none, so rows are plain ceil(len / W).
    std::uint64_t push_owned(const Cell *c, std::uint32_t n, bool open, bool wide = true) {
        Line ln;
        ln.wide = wide;
        put_owned(ln, c, n);
        return push_line(std::move(ln), open);
    }
    /// Append a new line referencing frozen rows in place: `len` cells laid
    /// row-major from slot `slot` (wrapping at the arena's end).
    std::uint64_t push_inplace(const FrozenPtr &f, std::size_t slot, std::uint32_t len, bool open, bool wide = true) {
        Line ln;
        ln.chunk = f;
        ln.off = slot;
        ln.len = len;
        ln.wide = wide;
        return push_line(std::move(ln), open);
    }
    /// Append cells to the open last line (it moves into the log's own
    /// arena if it was in place or not last there). A packed line at the end
    /// of its arenas grows in place, O(n): history spilled a batch at a time
    /// extends the same line over and over, and must not re-copy it each time.
    void extend_open(const Cell *c, std::uint32_t n, bool still_open) {
        Line &ln = lines_.back();
        if (ln.packed ? !append_packed(ln, c, n) : (ln.chunk || ln.len == 0)) {
            // re-encode the whole line: it may pack now, or no longer
            std::vector<Cell> tmp(static_cast<std::size_t>(ln.len) + n);
            copy(ln, 0, ln.len, tmp.data());
            std::copy(c, c + n, tmp.data() + ln.len);
            release(ln);
            ln.wide = true;
            put_owned(ln, tmp.data(), static_cast<std::uint32_t>(tmp.size()));
        } else if (!ln.packed) {
            extend_raw(ln, c, n);
        }
        open_ = still_open;
        dirty();
    }

    /// Approximate heap bytes of the log's own storage: what its arenas and
    /// line tables hold (holes not yet compacted included). Sizes, not
    /// capacities: a vector's spare room is an accident of its growth
    /// history and would swamp the comparison this is for.
    [[nodiscard]] std::size_t bytes_used() const noexcept {
        return cells_.size() * sizeof(Cell) + runs_.size() * sizeof(Run) + bytes_.size() +
               pens_.size() * (2 * sizeof(Pen) + 4 * sizeof(void *)) +   // the table and its index's nodes
               lines_.size() * sizeof(Line) + start_.size() * sizeof(std::uint64_t);
    }
    /// Testing: false stores every owned line raw (the reference a
    /// differential test compares the packed encoding against).
    void set_packing(bool on) noexcept { packing_ = on; }

    [[nodiscard]] bool open() const noexcept { return open_ && front_ < lines_.size(); }
    /// The open last line's cells, removed from the log (a resize rejoins it
    /// with the grid's rows). Its id is what its cells keep as a line.
    std::uint64_t take_open(std::vector<Cell> &out) {
        const Line &ln = lines_.back();
        const std::uint64_t id = first_id_ + lines_.size() - 1;
        const std::size_t at = out.size();
        out.resize(at + ln.len);
        copy(ln, 0, ln.len, out.data() + at);
        drop_back();
        open_ = false;
        dirty();
        return id;
    }

    void clear() {
        first_id_ += lines_.size();
        lines_.clear();
        start_.clear();
        cells_.clear();
        base_ = 0;
        dead_ = 0;
        runs_.clear();
        bytes_.clear();
        pens_.clear();
        pen_ix_.clear();
        last_pen_ = 0;
        live_pens_ = 0;
        live_runs_ = runs_freed_ = 0;
        rbase_ = bbase_ = 0;
        rdead_ = bdead_ = 0;
        forget_run();
        front_ = 0;
        head_rows_ = 0;
        open_ = false;
        total_ = 0;
        w_ = 0;
        ++seq_;
    }

    // ── the row view ────────────────────────────────────────────────────────

    /// Rebuild the view at width `w` (prefix sums over the lines). O(rows).
    void set_width(std::int32_t w) {
        settle_head();   // at the OLD width: evicted rows become a content cut
        w_ = std::max(w, 1);
        start_.resize(lines_.size());
        std::uint64_t acc = 0;
        for (std::size_t i = front_; i < lines_.size(); ++i) {
            start_[i] = acc;
            acc += rows_of(lines_[i], w_);
        }
        for (std::size_t i = 0; i < front_; ++i) start_[i] = 0;
        total_ = acc;
        ++seq_;
    }
    [[nodiscard]] std::int32_t width() const noexcept { return w_; }

    /// Visible history rows at the current width.
    [[nodiscard]] std::uint64_t rows() const noexcept {
        return front_ < lines_.size() ? total_ - start_[front_] - head_rows_ : 0;
    }

    /// Paint visible row `k` into dst[0, cols): its cells, Cell{} after.
    /// Returns the content length; `soft`: it wraps into the next row.
    std::uint32_t paint(std::uint64_t k, Cell *dst, std::int32_t cols, bool &soft) const {
        const auto [li, r] = locate(k);
        const Line &ln = lines_[li];
        const auto [at, take] = row_span(li, r);
        const std::uint32_t n = std::min<std::uint32_t>(take, static_cast<std::uint32_t>(std::max(cols, 0)));
        copy(ln, at, n, dst);
        std::fill(dst + n, dst + std::max(cols, 0), Cell{});
        soft = at + take < ln.len || (li + 1 == lines_.size() && open_);
        return n;
    }
    [[nodiscard]] bool soft(std::uint64_t k) const {
        const auto [li, r] = locate(k);
        const auto [at, take] = row_span(li, r);
        return at + take < lines_[li].len || (li + 1 == lines_.size() && open_);
    }
    /// The line holding visible row k, and the row's cell offset in it.
    [[nodiscard]] std::pair<std::uint64_t, std::uint32_t> line_at(std::uint64_t k) const {
        const auto [li, r] = locate(k);
        return {first_id_ + li, row_span(li, r).first};
    }
    /// First row of line `id` (visible indexing; negative if it begins above).
    [[nodiscard]] std::int64_t first_row(std::uint64_t id) const {
        const std::size_t li = static_cast<std::size_t>(id - first_id_);
        return static_cast<std::int64_t>(start_[li]) - static_cast<std::int64_t>(start_[front_] + head_rows_);
    }
    [[nodiscard]] bool has_line(std::uint64_t id) const noexcept {
        return id >= first_id_ + front_ && id < first_id_ + lines_.size();
    }
    [[nodiscard]] std::uint64_t next_id() const noexcept { return first_id_ + lines_.size(); }
    /// Cells of the last line (the open one, when open()).
    [[nodiscard]] std::uint32_t last_len() const noexcept { return lines_.empty() ? 0 : lines_.back().len; }
    /// Every visible line in order: f(id, len).
    template <class F> void each_line(F &&f) const {
        for (std::size_t i = front_; i < lines_.size(); ++i) f(first_id_ + i, lines_[i].len);
    }
    /// Every visible row at the current width, oldest first: f(cells, n, soft)
    /// -- the row's own cells (no padding: a row a wide glyph cut short is
    /// short), in place where they lie in one piece, else in `scratch`.
    /// Sequential, so walking a line is O(its rows), never a lookup per row.
    template <class F> void each_row(std::vector<Cell> &scratch, F &&f) const {
        for (std::size_t li = front_; li < lines_.size(); ++li) {
            const Line &ln = lines_[li];
            const bool last_open = li + 1 == lines_.size() && open_;
            const auto cellf = [&](std::uint32_t i) -> Cell { return cell(ln, i); };
            std::uint32_t at = li == front_ && head_rows_ > 0 ? row_off(li, head_rows_) : 0;
            do {
                const std::uint32_t take = at < ln.len ? take_at(cellf, ln.len, at, w_) : 0;
                const bool soft = at + take < ln.len || last_open;
                f(row_cells(ln, at, take, scratch), take, soft);
                at += take;
            } while (at < ln.len);
        }
    }
    /// Bumps on every change: the history epoch's source.
    [[nodiscard]] std::uint64_t seq() const noexcept { return seq_; }

    // ── edits a resize makes (all at the current width) ─────────────────────

    /// Drop the oldest `n` visible rows (the scrollback cap). O(1) amortised.
    void evict_rows(std::uint64_t n) {
        while (n > 0 && front_ < lines_.size()) {
            const std::uint64_t end = front_ + 1 < lines_.size() ? start_[front_ + 1] : total_;
            const std::uint64_t left = end - start_[front_] - head_rows_;
            if (n < left) { head_rows_ += static_cast<std::uint32_t>(n); break; }
            n -= left;
            release(lines_[front_]);
            ++front_;
            head_rows_ = 0;
        }
        if (front_ == lines_.size()) open_ = false;
        compact();
        ++seq_;
    }

    /// Remove the newest `n` visible rows (a widen pulls them back into the
    /// grid, which paints them first). A line cut in two keeps its head here,
    /// now OPEN: its last row soft-wraps into the grid.
    void drop_back_rows(std::uint64_t n) {
        while (n > 0 && front_ < lines_.size()) {
            const std::size_t li = lines_.size() - 1;
            const std::uint64_t lrows = total_ - start_[li] - (li == front_ ? head_rows_ : 0);
            if (n >= lrows) {
                n -= lrows;
                total_ = start_[li];
                if (li == front_) head_rows_ = 0;
                drop_back();
                open_ = false;
                continue;
            }
            const std::uint32_t keep = static_cast<std::uint32_t>(total_ - start_[li] - n);
            Line &ln = lines_[li];
            const std::uint32_t cut = row_off(li, keep);
            if (ln.packed) cut_packed(ln, cut);
            else if (!ln.chunk) dead_ += ln.len - cut;
            ln.len = cut;
            total_ = start_[li] + keep;
            open_ = true;
            n = 0;
        }
        ++seq_;
    }

    /// The reference reflow re-cut every painted history row on each resize:
    /// a soft row ending in a blank whose NEXT row starts with a wide glyph
    /// lost that blank (it reads as the padding a wide glyph leaves) -- or,
    /// when the cell before it is a wide lead, had it replaced by a spacer.
    /// Apply exactly that at the current width, segmenting by the rows as
    /// they are now (the reference cut row by row), and append each visible
    /// row's (line id, cell offset after the edits) to `map`: the old-row
    /// table a resize remaps from. Lines without wide glyphs cannot change
    /// and cost one integer per row; no cell of theirs is read.
    void recut(std::vector<std::pair<std::uint64_t, std::uint32_t>> &map) {
        settle_head();
        bool changed = false;
        const auto w = static_cast<std::uint32_t>(w_);
        for (std::size_t li = front_; li < lines_.size(); ++li) {
            Line &ln = lines_[li];
            const std::uint64_t id = first_id_ + li;
            const bool closed = !(li + 1 == lines_.size() && open_);
            // a closed line's last row is a HARD row: the reference trimmed its
            // trailing blanks again (they can come from a soft row before it)
            const bool trail = closed && ln.len > 0 && cell(ln, ln.len - 1).blank();
            if (!ln.wide && !trail) {
                const std::uint32_t rows = ln.len == 0 ? 1 : (ln.len + w - 1) / w;
                for (std::uint32_t r = 0; r < rows; ++r) map.emplace_back(id, r * w);
                continue;
            }
            edits_.clear();
            const auto cellf = [&](std::uint32_t i) -> Cell { return cell(ln, i); };
            std::uint32_t at = 0, shift = 0, last_at = 0;
            do {
                const std::uint32_t take = take_at(cellf, ln.len, at, w_);
                map.emplace_back(id, at - shift);
                last_at = at;
                const std::uint32_t end = at + take;
                if (end < ln.len && take == w && cell(ln, end - 1).blank() && cell(ln, end).width == 2) {
                    if (end >= 2 && cell(ln, end - 2).width == 2) {
                        edits_.push_back({end - 1, true});
                    } else {
                        edits_.push_back({end - 1, false});
                        ++shift;
                    }
                }
                at = end;
            } while (at < ln.len);
            std::uint32_t t = ln.len;
            bool pad = false;
            if (closed) {
                while (t > last_at && cell(ln, t - 1).blank()) --t;
                pad = t > last_at && cell(ln, t - 1).width == 2;
            }
            if (edits_.empty() && t == ln.len && !pad) continue;
            // A line ending in a wide glyph whose spacer is already there: the
            // trim took the (blank) spacer and `pad` puts the same one back.
            // The common case for agent output -- and it used to copy and
            // compare the whole line, every line like it, on every resize.
            if (edits_.empty() && pad && t + 1 == ln.len) {
                const Cell sp = cell(ln, t);
                Cell want{};
                want.pen = cell(ln, t - 1).pen;
                want.width = 0;
                if (sp == want) continue;
            }
            std::vector<Cell> next;
            next.reserve(t + 1);
            std::size_t e = 0;
            for (std::uint32_t i = 0; i < t; ++i) {
                if (e < edits_.size() && edits_[e].at == i) {
                    if (edits_[e].spacer) {
                        Cell sp{};
                        sp.pen = cell(ln, i - 1).pen;
                        sp.width = 0;
                        next.push_back(sp);
                    }
                    ++e;
                    continue;
                }
                next.push_back(cell(ln, i));
            }
            if (pad) {
                Cell sp{};
                sp.pen = cell(ln, t - 1).pen;
                sp.width = 0;
                next.push_back(sp);
            }
            if (next.size() == ln.len) {   // a re-synthesised spacer that was already there
                bool same = true;
                for (std::uint32_t i = 0; same && i < ln.len; ++i) same = next[i] == cell(ln, i);
                if (same) continue;
            }
            release(ln);
            put_owned(ln, next.data(), static_cast<std::uint32_t>(next.size()));
            changed = true;
        }
        if (changed) set_width(w_);
    }

private:
    struct Line {
        FrozenPtr chunk;          // null: owned (cells_[off - base_], or packed: bytes_[off - bbase_])
        std::uint64_t off = 0;    // owned: virtual offset; in place: slot of the first row
        std::uint64_t roff = 0;   // packed: virtual offset of its first run in runs_
        std::uint32_t len = 0;
        std::uint32_t skip = 0;   // in place: cells of the first slot before the content
        std::uint32_t nruns = 0;  // packed: its style runs
        bool wide = true;         // may hold a width-2 glyph: rows are walked
        bool packed = false;      // owned as a byte a cell plus style runs
    };
    /// `count` cells of one style: the pen (an index into the palette pens_:
    /// a Pen is 16 bytes and a line has few, the scrollback few distinct
    /// ones) and the link. Eight bytes a run.
    struct Run {
        std::uint32_t count;
        std::uint16_t pen;
        std::uint16_t link;
    };
    static_assert(sizeof(Run) == 8);
    struct PenHash {
        std::size_t operator()(const Pen &p) const noexcept {
            std::uint64_t a[2];
            std::memcpy(a, &p, sizeof a);
            return static_cast<std::size_t>((a[0] * 0x9E3779B97F4A7C15ull) ^ (a[1] + (a[0] >> 29)));
        }
    };
    struct Edit { std::uint32_t at; bool spacer; };
    std::vector<Edit> edits_;

    [[nodiscard]] Cell cell(const Line &ln, std::uint32_t i) const noexcept {
        if (ln.packed) return packed_cell(ln, find_run(ln, i).first, i);
        if (!ln.chunk) return cells_[static_cast<std::size_t>(ln.off - base_) + i];
        const Frozen &f = *ln.chunk;
        const std::uint64_t q = ln.skip + static_cast<std::uint64_t>(i);
        const std::size_t cols = static_cast<std::size_t>(f.cols);
        std::size_t slot = static_cast<std::size_t>(ln.off) + static_cast<std::size_t>(q / cols);
        if (slot >= f.cap) slot -= f.cap;
        return f.data[slot * cols + static_cast<std::size_t>(q % cols)];
    }
    /// Cell i of a packed line, whose run (index in the line) is k.
    [[nodiscard]] Cell packed_cell(const Line &ln, std::uint32_t k, std::uint32_t i) const noexcept {
        const Run &r = runs_[static_cast<std::size_t>(ln.roff - rbase_) + k];
        Cell c;
        c.cp = bytes_[static_cast<std::size_t>(ln.off - bbase_) + i];
        c.pen = pens_[r.pen];
        c.link = r.link;
        return c;
    }
    /// The run of a packed line holding cell i, and that run's first cell.
    /// Reads walk (row after row, cell after cell, or back over trailing
    /// blanks), so the search steps from the last run found: O(1) a read in
    /// a scan, and a line has a handful of runs anyway.
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> find_run(const Line &ln, std::uint32_t i) const noexcept {
        const Run *r = runs_.data() + (ln.roff - rbase_);
        std::uint32_t k = 0, start = 0;
        if (hint_roff_ == ln.roff) { k = hint_rk_; start = hint_rstart_; }
        while (i < start) { --k; start -= r[k].count; }
        while (i - start >= r[k].count) { start += r[k].count; ++k; }
        hint_roff_ = ln.roff; hint_rk_ = k; hint_rstart_ = start;
        return {k, start};
    }
    /// Run offsets moved or counts changed under the hint: drop it.
    void forget_run() noexcept { hint_roff_ = ~std::uint64_t{0}; }
    /// Cells [at, at + n) of a line: in place when they're in one piece.
    [[nodiscard]] const Cell *row_cells(const Line &ln, std::uint32_t at, std::uint32_t n, std::vector<Cell> &scratch) const {
        if (n == 0) return nullptr;
        if (ln.packed) {
            scratch.resize(n);
            copy(ln, at, n, scratch.data());
            return scratch.data();
        }
        if (!ln.chunk) return cells_.data() + (ln.off - base_) + at;
        const Frozen &f = *ln.chunk;
        const std::size_t cols = static_cast<std::size_t>(f.cols);
        const std::uint64_t q = ln.skip + static_cast<std::uint64_t>(at);
        if (q % cols + n <= cols) {
            std::size_t slot = static_cast<std::size_t>(ln.off) + static_cast<std::size_t>(q / cols);
            if (slot >= f.cap) slot -= f.cap;
            return f.data + slot * cols + static_cast<std::size_t>(q % cols);
        }
        scratch.resize(n);
        copy(ln, at, n, scratch.data());
        return scratch.data();
    }
    void copy(const Line &ln, std::uint32_t at, std::uint32_t n, Cell *dst) const noexcept {
        if (n == 0) return;
        if (ln.packed) {   // decode: one run lookup, then run after run
            auto [k, start] = find_run(ln, at);
            const Run *r = runs_.data() + (ln.roff - rbase_);
            const std::uint8_t *b = bytes_.data() + (ln.off - bbase_);
            std::uint32_t i = at;
            const std::uint32_t end = at + n;
            while (i < end) {
                const std::uint32_t stop = std::min(end, start + r[k].count);
                Cell c;
                c.pen = pens_[r[k].pen];
                c.link = r[k].link;
                for (; i < stop; ++i) {
                    c.cp = b[i];
                    *dst++ = c;
                }
                if (i < end) { start += r[k].count; ++k; }
            }
            hint_roff_ = ln.roff; hint_rk_ = k; hint_rstart_ = start;
            return;
        }
        if (!ln.chunk) {
            std::memcpy(dst, cells_.data() + (ln.off - base_) + at, static_cast<std::size_t>(n) * sizeof(Cell));
            return;
        }
        const Frozen &f = *ln.chunk;
        const std::size_t cols = static_cast<std::size_t>(f.cols);
        std::uint64_t q = ln.skip + static_cast<std::uint64_t>(at);
        while (n > 0) {
            std::size_t slot = static_cast<std::size_t>(ln.off) + static_cast<std::size_t>(q / cols);
            if (slot >= f.cap) slot -= f.cap;
            const std::size_t col = static_cast<std::size_t>(q % cols);
            const std::uint32_t k = static_cast<std::uint32_t>(std::min<std::size_t>(n, cols - col));
            std::memcpy(dst, f.data + slot * cols + col, static_cast<std::size_t>(k) * sizeof(Cell));
            dst += k;
            q += k;
            n -= k;
        }
    }

    [[nodiscard]] std::uint32_t rows_of(const Line &ln, std::int32_t w) const noexcept {
        if (ln.len == 0) return 1;
        if (!ln.wide) return (ln.len + static_cast<std::uint32_t>(w) - 1) / static_cast<std::uint32_t>(w);
        std::uint32_t r = 0, at = 0;
        do {
            at += take_at([&](std::uint32_t i) -> Cell { return cell(ln, i); }, ln.len, at, w);
            ++r;
        } while (at < ln.len);
        return r;
    }
    /// Cell offset of row `r` of line `li` at the current width.
    [[nodiscard]] std::uint32_t row_off(std::size_t li, std::uint32_t r) const noexcept {
        const Line &ln = lines_[li];
        if (!ln.wide) return std::min(r * static_cast<std::uint32_t>(w_), ln.len);
        std::uint32_t at = 0, i = 0;
        if (hint_line_ == li && hint_w_ == w_ && hint_seq_ == seq_ && hint_row_ <= r) { at = hint_at_; i = hint_row_; }
        for (; i < r && at < ln.len; ++i)
            at += take_at([&](std::uint32_t j) -> Cell { return cell(ln, j); }, ln.len, at, w_);
        hint_line_ = li; hint_row_ = r; hint_at_ = at; hint_w_ = w_; hint_seq_ = seq_;
        return at;
    }
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> row_span(std::size_t li, std::uint32_t r) const noexcept {
        const Line &ln = lines_[li];
        const std::uint32_t at = row_off(li, r);
        if (!ln.wide) return {at, std::min<std::uint32_t>(static_cast<std::uint32_t>(w_), ln.len - at)};
        const std::uint32_t take = at < ln.len ? take_at([&](std::uint32_t j) -> Cell { return cell(ln, j); }, ln.len, at, w_) : 0;
        return {at, take};
    }
    [[nodiscard]] std::pair<std::size_t, std::uint32_t> locate(std::uint64_t k) const noexcept {
        const std::uint64_t a = start_[front_] + head_rows_ + k;
        const auto it = std::upper_bound(start_.begin() + static_cast<std::ptrdiff_t>(front_), start_.end(), a);
        const std::size_t li = static_cast<std::size_t>(it - start_.begin()) - 1;
        return {li, static_cast<std::uint32_t>(a - start_[li])};
    }

    std::uint64_t push_line(Line ln, bool open) {
        start_.push_back(total_);
        total_ += w_ > 0 ? rows_of(ln, w_) : 1;
        lines_.push_back(std::move(ln));
        open_ = open;
        ++seq_;
        return first_id_ + lines_.size() - 1;
    }
    /// A cell the packed encoding holds exactly: one byte of glyph, single
    /// width, no cluster marks (its pen and link go to the run).
    [[nodiscard]] static bool packable(const Cell &c) noexcept {
        return c.width == 1 && c.marks == 0 && c.cp < 0x100;
    }
    /// The pen's index in the table, adding it; -1 when the table is full
    /// (the caller stores the line raw: a u16 index names 65536 pens).
    [[nodiscard]] std::int32_t pen_index(const Pen &p) {
        if (last_pen_ < pens_.size() && pens_[last_pen_] == p) return static_cast<std::int32_t>(last_pen_);
        if (const auto it = pen_ix_.find(p); it != pen_ix_.end()) {
            last_pen_ = it->second;
            return it->second;
        }
        if (pens_.size() >= kMaxPens) return -1;
        last_pen_ = static_cast<std::uint16_t>(pens_.size());
        pen_ix_.emplace(p, last_pen_);
        pens_.push_back(p);
        return last_pen_;
    }
    /// Encode c[0, n) at the end of runs_/bytes_, continuing `last` (the
    /// line's last run, if it is the arena's last) where pen and link match.
    /// False -- and the arenas as they were -- if the pen table filled.
    [[nodiscard]] bool encode(const Cell *c, std::uint32_t n, bool merge_last) {
        const std::size_t r0 = runs_.size(), b0 = bytes_.size();
        const std::uint32_t count0 = merge_last ? runs_.back().count : 0;
        bytes_.resize(b0 + n);
        std::uint8_t *b = bytes_.data() + b0;
        for (std::uint32_t i = 0; i < n; ++i) {
            b[i] = static_cast<std::uint8_t>(c[i].cp);
            if ((merge_last || runs_.size() > r0) && runs_.back().link == c[i].link && pens_[runs_.back().pen] == c[i].pen) {
                ++runs_.back().count;
                continue;
            }
            const std::int32_t p = pen_index(c[i].pen);
            if (p < 0) {
                runs_.resize(r0);
                if (merge_last) runs_.back().count = count0;
                bytes_.resize(b0);
                return false;
            }
            runs_.push_back(Run{1, static_cast<std::uint16_t>(p), c[i].link});
        }
        return true;
    }
    /// Store c[0, n) as line `ln`'s owned content (ln holds nothing now):
    /// packed when every cell packs and the pen table has room, else raw.
    void put_owned(Line &ln, const Cell *c, std::uint32_t n) {
        ln.chunk.reset();
        ln.skip = 0;
        ln.len = n;
        ln.packed = false;
        ln.nruns = 0;
        forget_run();
        if (packing_ && n > 0 && std::all_of(c, c + n, packable)) {
            // a full pen table gets one garbage collection (if it is mostly
            // garbage: amortised) before the line gives up and goes raw
            for (int attempt = 0; attempt < 2; ++attempt) {
                const std::uint64_t roff = rbase_ + runs_.size(), boff = bbase_ + bytes_.size();
                if (encode(c, n, false)) {
                    ln.packed = true;
                    ln.off = boff;
                    ln.roff = roff;
                    ln.nruns = static_cast<std::uint32_t>(rbase_ + runs_.size() - roff);
                    ln.wide = false;   // all single width: rows are plain ceil(len / W)
                    return;
                }
                if (attempt > 0 || !pens_due()) break;
                compact_packed();
            }
        }
        ln.off = base_ + cells_.size();
        cells_.insert(cells_.end(), c, c + n);
    }
    /// Grow a packed line in place by c[0, n): only when it is last in both
    /// arenas and the cells pack. False leaves it untouched (re-encode it).
    [[nodiscard]] bool append_packed(Line &ln, const Cell *c, std::uint32_t n) {
        if (!packing_ || ln.off + ln.len != bbase_ + bytes_.size() || ln.roff + ln.nruns != rbase_ + runs_.size())
            return false;
        if (!std::all_of(c, c + n, packable)) return false;
        forget_run();
        if (!encode(c, n, ln.nruns > 0)) return false;
        ln.len += n;
        ln.nruns = static_cast<std::uint32_t>(rbase_ + runs_.size() - ln.roff);
        return true;
    }
    /// The raw half of extend_open: cells at the end of cells_.
    void extend_raw(Line &ln, const Cell *c, std::uint32_t n) {
        if (ln.off + ln.len != base_ + cells_.size()) {   // not at the end: move it there
            const std::uint64_t at = base_ + cells_.size();
            cells_.insert(cells_.end(), cells_.begin() + static_cast<std::ptrdiff_t>(ln.off - base_),
                          cells_.begin() + static_cast<std::ptrdiff_t>(ln.off - base_ + ln.len));
            dead_ += ln.len;
            ln.off = at;
        }
        cells_.insert(cells_.end(), c, c + n);
        ln.len += n;
        ln.wide = true;
    }
    /// A packed line keeps only its first `keep` cells (the rest: dead, or
    /// handed back to the arenas when they end there).
    void cut_packed(Line &ln, std::uint32_t keep) {
        std::uint32_t nr = 0;
        if (keep > 0) {
            const auto [k, start] = find_run(ln, keep - 1);
            runs_[static_cast<std::size_t>(ln.roff - rbase_) + k].count = keep - start;
            nr = k + 1;
        }
        forget_run();
        if (ln.roff + ln.nruns == rbase_ + runs_.size()) runs_.resize(static_cast<std::size_t>(ln.roff - rbase_) + nr);
        else rdead_ += ln.nruns - nr;
        runs_freed_ += ln.nruns - nr;
        if (ln.off + ln.len == bbase_ + bytes_.size()) bytes_.resize(static_cast<std::size_t>(ln.off - bbase_) + keep);
        else bdead_ += ln.len - keep;
        ln.nruns = nr;
        ln.len = keep;
    }
    void own(Line &ln) {
        if (!ln.chunk) return;
        std::vector<Cell> tmp(ln.len);
        copy(ln, 0, ln.len, tmp.data());
        put_owned(ln, tmp.data(), static_cast<std::uint32_t>(tmp.size()));
    }
    void erase_at(std::size_t li, std::uint32_t i) {
        Line &ln = lines_[li];
        std::vector<Cell> tmp(ln.len);
        copy(ln, 0, ln.len, tmp.data());
        tmp.erase(tmp.begin() + i);
        release(ln);
        put_owned(ln, tmp.data(), static_cast<std::uint32_t>(tmp.size()));
        ++seq_;
    }
    void release(Line &ln) {
        if (ln.packed) {
            cut_packed(ln, 0);
            ln.packed = false;
        } else if (!ln.chunk) {
            dead_ += ln.len;
        }
        ln.chunk.reset();
        ln.skip = 0;
        ln.off = base_ + cells_.size();   // a raw, empty line: nothing to read anywhere
        ln.len = 0;   // counted once; a released line holds nothing
    }
    void drop_back() {
        release(lines_.back());
        lines_.pop_back();
        start_.resize(lines_.size());
        if (front_ > lines_.size()) front_ = lines_.size();
    }
    /// Turn rows evicted from the front line into a content cut.
    void settle_head() {
        if (head_rows_ == 0 || front_ >= lines_.size()) { head_rows_ = 0; return; }
        Line &ln = lines_[front_];
        const std::uint32_t cut = row_off(front_, head_rows_);
        if (ln.chunk) {
            ln.skip += cut;
        } else if (ln.packed) {   // cut the head off its runs and bytes, still packed
            std::uint32_t k = ln.nruns;
            if (cut < ln.len) {
                const auto [rk, start] = find_run(ln, cut);
                runs_[static_cast<std::size_t>(ln.roff - rbase_) + rk].count -= cut - start;
                k = rk;
            }
            forget_run();
            ln.roff += k;
            ln.nruns -= k;
            rdead_ += k;
            runs_freed_ += k;
            ln.off += cut;
            bdead_ += cut;
        } else {
            ln.off += cut;
            dead_ += cut;
        }
        ln.len -= cut;
        start_[front_] += head_rows_;
        head_rows_ = 0;
        ++seq_;
    }
    /// Reclaim dead space once it is half the arena: O(1) amortised.
    void compact() {
        if (front_ > 0 && front_ * 2 >= lines_.size()) {
            lines_.erase(lines_.begin(), lines_.begin() + static_cast<std::ptrdiff_t>(front_));
            start_.erase(start_.begin(), start_.begin() + static_cast<std::ptrdiff_t>(front_));
            first_id_ += front_;
            front_ = 0;
        }
        for (std::size_t i = 0; i < front_; ++i) lines_[i].len = 0;   // dead: nothing to read
        compact_packed();
        if (dead_ * 2 < cells_.size() + 1) return;
        // Only LIVE lines [front_, end) own cells: an evicted line awaiting
        // erasure keeps a stale offset (and, released, no chunk -- it would
        // pass for owned and copy cells that are gone).
        std::vector<Cell> keep;
        std::uint64_t live = 0;
        for (std::size_t i = front_; i < lines_.size(); ++i) if (!lines_[i].chunk && !lines_[i].packed) live += lines_[i].len;
        keep.reserve(static_cast<std::size_t>(live));
        const std::uint64_t nb = base_ + cells_.size();   // new virtual base: offsets stay unique
        for (std::size_t i = front_; i < lines_.size(); ++i) {
            Line &ln = lines_[i];
            if (ln.chunk || ln.packed) continue;
            const std::uint64_t at = nb + keep.size();
            keep.insert(keep.end(), cells_.begin() + static_cast<std::ptrdiff_t>(ln.off - base_),
                        cells_.begin() + static_cast<std::ptrdiff_t>(ln.off - base_ + ln.len));
            ln.off = at;
        }
        for (std::size_t i = 0; i < front_; ++i) lines_[i].len = 0;   // dead: nothing to read
        cells_ = std::move(keep);
        base_ = nb;
        dead_ = 0;
    }
    /// The pen table wants a rebuild: big, and either mostly added since the
    /// last (more than double what was live then) or with as many runs
    /// freed since as were live then -- a full table of pens that were live
    /// once must still be collected when their lines go, or every new line
    /// would be forced raw for the rest of the session. Both keep the
    /// O(live runs) rebuild amortised against the work since the last.
    [[nodiscard]] bool pens_due() const noexcept {
        return pens_.size() >= kMaxPens / 2 && (pens_.size() > 2 * live_pens_ || runs_freed_ > live_runs_);
    }
    /// The packed arenas' compaction, on the same terms as cells_'s: once
    /// either is half dead. The pen table is rebuilt in the same pass from
    /// the live runs alone (and the pass runs for that alone when due).
    void compact_packed() {
        const bool runs_due = rdead_ * 2 >= runs_.size() + 1 || bdead_ * 2 >= bytes_.size() + 1;
        if (!runs_due && !pens_due()) return;
        for (std::size_t i = 0; i < front_; ++i) { lines_[i].packed = false; lines_[i].nruns = 0; }
        std::vector<Run> runs;
        std::vector<std::uint8_t> bytes;
        std::uint64_t nr = 0, nby = 0;
        for (std::size_t i = front_; i < lines_.size(); ++i)
            if (lines_[i].packed) { nr += lines_[i].nruns; nby += lines_[i].len; }
        runs.reserve(static_cast<std::size_t>(nr));
        bytes.reserve(static_cast<std::size_t>(nby));
        std::vector<Pen> old_pens = std::move(pens_);
        pens_.clear();
        pen_ix_.clear();
        last_pen_ = 0;
        const std::uint64_t nrb = rbase_ + runs_.size(), nbb = bbase_ + bytes_.size();   // offsets stay unique
        for (std::size_t i = front_; i < lines_.size(); ++i) {
            Line &ln = lines_[i];
            if (!ln.packed) continue;
            const Run *r = runs_.data() + (ln.roff - rbase_);
            const std::uint64_t ro = nrb + runs.size(), bo = nbb + bytes.size();
            for (std::uint32_t k = 0; k < ln.nruns; ++k) {
                // (never full: at most the pens the old table already held)
                const std::int32_t p = pen_index(old_pens[r[k].pen]);
                runs.push_back(Run{r[k].count, static_cast<std::uint16_t>(p), r[k].link});
            }
            const std::uint8_t *b = bytes_.data() + (ln.off - bbase_);
            bytes.insert(bytes.end(), b, b + ln.len);
            ln.roff = ro;
            ln.off = bo;
        }
        runs_ = std::move(runs);
        bytes_ = std::move(bytes);
        rbase_ = nrb;
        bbase_ = nbb;
        rdead_ = bdead_ = 0;
        live_pens_ = pens_.size();
        live_runs_ = runs_.size();
        runs_freed_ = 0;
        forget_run();
    }
    void dirty() { ++seq_; if (w_ > 0) set_width(w_); }

    std::vector<Line> lines_;
    std::vector<std::uint64_t> start_;   // per line: first row (absolute since the last set_width)
    std::size_t front_ = 0;              // lines_[0, front_) evicted, awaiting compaction
    std::uint32_t head_rows_ = 0;        // rows of lines_[front_] evicted at this width
    std::uint64_t total_ = 0;            // rows of lines_[...] at w_, counting evicted ones
    std::uint64_t first_id_ = 0;         // id of lines_[0]
    std::vector<Cell> cells_;            // owned lines' cells (with holes; compacted)
    std::uint64_t base_ = 0, dead_ = 0;
    // Packed lines: their style runs and their glyph bytes, each with a
    // virtual base and a dead count, compacted like cells_.
    std::vector<Run> runs_;
    std::vector<std::uint8_t> bytes_;
    std::uint64_t rbase_ = 0, rdead_ = 0, bbase_ = 0, bdead_ = 0;
    // The pens packed runs name, and the way back (garbage-collected by
    // compact_packed; live_pens_: its size after the last rebuild).
    static constexpr std::size_t kMaxPens = std::size_t{1} << 16;
    std::vector<Pen> pens_;
    std::unordered_map<Pen, std::uint16_t, PenHash> pen_ix_;
    std::uint16_t last_pen_ = 0;
    std::size_t live_pens_ = 0;
    std::uint64_t live_runs_ = 0, runs_freed_ = 0;   // runs at the last rebuild, and freed since
    bool packing_ = true;
    bool open_ = false;                  // the last line soft-wraps into what follows
    std::int32_t w_ = 0;
    std::uint64_t seq_ = 0;
    mutable std::size_t hint_line_ = ~std::size_t{0};
    mutable std::uint32_t hint_row_ = 0, hint_at_ = 0;
    mutable std::int32_t hint_w_ = 0;
    mutable std::uint64_t hint_seq_ = 0;
    // find_run's: the packed line (its run and byte offsets) last searched,
    // the run found and that run's first cell
    mutable std::uint64_t hint_roff_ = ~std::uint64_t{0};
    mutable std::uint32_t hint_rk_ = 0, hint_rstart_ = 0;
};

}  // namespace toe::term

#endif  // TOE_TERM_LINELOG_HPP
