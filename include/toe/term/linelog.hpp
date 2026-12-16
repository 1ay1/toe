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
// line scrollback is a megabyte, not fifteen. A line of any other glyphs
// (CJK, emoji, a wide lead and its spacer, a cluster of marks) packs as a
// 4-byte word a cell instead: the code point, the width and the cluster's
// mark index (when it is under 512). Only what fits neither stays raw cells
// (cells_). Reads synthesise the same Cell by value, so nothing above
// can tell them apart; an open line extended at the arenas' end appends
// in place (O(appended)), whichever way it is held.
//
// Exactness: every row reads back as re-wrapping its line would paint it
// (take cells, Cell{} padding, soft flag on all rows but a closed line's
// last). tests/reflow_oracle_test.cpp pins Screen bit for bit against the
// grid-based reference.

#ifndef TOE_TERM_LINELOG_HPP
#define TOE_TERM_LINELOG_HPP

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "toe/term/cell.hpp"
#include "toe/term/rowring.hpp"
#include "toe/core/target.hpp"

#if defined(TOE_FORCE_SCALAR)
#elif TOE_ISA_SSE2
#include <emmintrin.h>
#define TOE_LOG_SSE2 1
#elif TOE_ISA_NEON
#include <arm_neon.h>
#define TOE_LOG_NEON 1
#endif

namespace toe::term {

namespace linelog_detail {
struct Words {
    std::uint64_t a, b, c;
};
static_assert(sizeof(Words) == sizeof(Cell) && offsetof(Cell, cp) == 0 && offsetof(Cell, pen) == 4 &&
              offsetof(Cell, link) == 22, "the masks below name Cell's bytes");
/// The mask clearing bytes [from, to) of a Cell (and [from2, to2)).
constexpr Words mask_out(std::size_t from, std::size_t to, std::size_t from2 = 0, std::size_t to2 = 0) {
    std::array<std::uint8_t, sizeof(Words)> m{};
    for (std::size_t i = 0; i < m.size(); ++i)
        m[i] = (i >= from && i < to) || (i >= from2 && i < to2) ? 0 : 0xFF;
    return std::bit_cast<Words>(m);
}
inline constexpr std::size_t kCpLow = std::endian::native == std::endian::little ? 0 : 3;
inline constexpr Words kByteRun = mask_out(kCpLow, kCpLow + 1);   // the glyph byte

/// How far a byte run goes from cell `j` (cells [j, n) of c), its first
/// cell's words `k`: the first cell from j that differs from k in more than
/// its glyph byte, writing the bytes of those before it to b. Two cells are
/// 48 bytes, three 16-byte vectors: one masked compare takes two at a time.
inline std::uint32_t byte_run_end(const Cell *c, std::uint32_t j, std::uint32_t n, const Words &k,
                                  std::uint8_t *b) noexcept {
#if defined(TOE_LOG_SSE2) || defined(TOE_LOG_NEON)
    if (n - j >= 2) {
        // the run's first cell twice, and the mask of everything but the
        // two glyph bytes (cell 0's byte 0 and cell 1's byte 24, i.e. byte
        // 8 of the second vector)
        alignas(16) std::uint8_t kk[48], mm[48];
        std::memcpy(kk, &k, 24);
        std::memcpy(kk + 24, &k, 24);
        const Words m = kByteRun;
        std::memcpy(mm, &m, 24);
        std::memcpy(mm + 24, &m, 24);
#if defined(TOE_LOG_SSE2)
        // (the third vector of a pair, bytes 32..47, holds no glyph byte:
        // compared whole, unmasked)
        const auto ld = [](const void *p) { return _mm_loadu_si128(static_cast<const __m128i *>(p)); };
        const __m128i k0 = ld(kk), k1 = ld(kk + 16), k2 = ld(kk + 32);
        const __m128i m0 = ld(mm), m1 = ld(mm + 16);
        const __m128i zero = _mm_setzero_si128();
        const auto pair = [&](const std::uint8_t *q) {
            return _mm_or_si128(_mm_or_si128(_mm_and_si128(_mm_xor_si128(ld(q), k0), m0),
                                             _mm_and_si128(_mm_xor_si128(ld(q + 16), k1), m1)),
                                _mm_xor_si128(ld(q + 32), k2));
        };
        // four cells a branch while they all match (a run is usually the
        // whole line); the pairs below find where one stops
        for (; n - j >= 4; j += 4) {
            const auto *q = reinterpret_cast<const std::uint8_t *>(c + j);
            const __m128i p0 = pair(q);
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_or_si128(p0, pair(q + 48)), zero)) != 0xFFFF) {
                // a miss in these four: if not in the first two, they go
                // (the pair loop takes it from the second two)
                if (_mm_movemask_epi8(_mm_cmpeq_epi8(p0, zero)) == 0xFFFF) {
                    b[j] = static_cast<std::uint8_t>(c[j].cp);
                    b[j + 1] = static_cast<std::uint8_t>(c[j + 1].cp);
                    j += 2;
                }
                break;
            }
            b[j] = static_cast<std::uint8_t>(c[j].cp);
            b[j + 1] = static_cast<std::uint8_t>(c[j + 1].cp);
            b[j + 2] = static_cast<std::uint8_t>(c[j + 2].cp);
            b[j + 3] = static_cast<std::uint8_t>(c[j + 3].cp);
        }
        for (; n - j >= 2; j += 2) {
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(pair(reinterpret_cast<const std::uint8_t *>(c + j)), zero)) != 0xFFFF) break;
            b[j] = static_cast<std::uint8_t>(c[j].cp);
            b[j + 1] = static_cast<std::uint8_t>(c[j + 1].cp);
        }
#else
        const uint8x16_t k0 = vld1q_u8(kk), k1 = vld1q_u8(kk + 16), k2 = vld1q_u8(kk + 32);
        const uint8x16_t m0 = vld1q_u8(mm), m1 = vld1q_u8(mm + 16);
        for (; n - j >= 2; j += 2) {
            const auto *q = reinterpret_cast<const std::uint8_t *>(c + j);
            const uint8x16_t v = vorrq_u8(vorrq_u8(vandq_u8(veorq_u8(vld1q_u8(q), k0), m0),
                                                   vandq_u8(veorq_u8(vld1q_u8(q + 16), k1), m1)),
                                          veorq_u8(vld1q_u8(q + 32), k2));
            const uint64x2_t w = vreinterpretq_u64_u8(v);
            if ((vgetq_lane_u64(w, 0) | vgetq_lane_u64(w, 1)) != 0) break;
            b[j] = static_cast<std::uint8_t>(c[j].cp);
            b[j + 1] = static_cast<std::uint8_t>(c[j + 1].cp);
        }
#endif
    }
#endif
    for (; j < n; ++j) {
        Words w;
        std::memcpy(&w, c + j, sizeof w);
        if ((((w.a ^ k.a) & kByteRun.a) | ((w.b ^ k.b) & kByteRun.b) | ((w.c ^ k.c) & kByteRun.c)) != 0) break;
        b[j] = static_cast<std::uint8_t>(c[j].cp);
    }
    return j;
}
}  // namespace linelog_detail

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
    /// `w`: w cells, one fewer if that would split a double-width glyph (a
    /// lead and its spacer). A lead with no spacer after it -- a grid row's
    /// last cell, as the screen left it -- is one cell, and fits.
    template <class At>
    static std::uint32_t take_at(At cell, std::uint32_t len, std::uint32_t at, std::int32_t w) noexcept {
        std::uint32_t take = std::min<std::uint32_t>(static_cast<std::uint32_t>(std::max(w, 1)), len - at);
        if (take > 1 && at + take < len && cell(at + take - 1).width == 2 && cell(at + take).width == 0) --take;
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
        ln.chunk = chunk_ref(f);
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
        chunks_.clear();
        free_chunks_.clear();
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
        ++edit_seq_;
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
        ++edit_seq_;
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
    /// Bumps on the changes that rewrite rows -- not on a line pushed after a
    /// closed one, nor on eviction. Between bumps, visible row k is the row
    /// numbered row_base() + k, whatever was pushed or evicted since: a cache
    /// of painted rows keyed so stays good across a flood.
    [[nodiscard]] std::uint64_t edit_seq() const noexcept { return edit_seq_; }
    [[nodiscard]] std::uint64_t row_base() const noexcept {
        return front_ < lines_.size() ? start_[front_] + head_rows_ : total_;
    }

    // ── edits a resize makes (all at the current width) ─────────────────────

    /// Cells in the last row of the last line, at the current width (0: no
    /// line, or an empty one). Short of the width when a wide glyph wrapped
    /// off its end: what extends the line must pad it first, or the new
    /// cells would fill that gap.
    [[nodiscard]] std::uint32_t last_row_len() const noexcept {
        if (lines_.size() <= front_ || w_ <= 0) return 0;
        const std::size_t li = lines_.size() - 1;
        const Line &ln = lines_[li];
        if (ln.len == 0) return 0;
        if (!ln.wide) return ln.len - (ln.len - 1) / static_cast<std::uint32_t>(w_) * static_cast<std::uint32_t>(w_);
        return row_span(li, rows_of(ln, w_) - 1).second;
    }
    /// Drop the oldest `n` visible rows (the scrollback cap). O(1) amortised.
    void evict_rows(std::uint64_t n) {
        while (n > 0 && front_ < lines_.size()) {
            const std::uint64_t end = front_ + 1 < lines_.size() ? start_[front_ + 1] : total_;
            const std::uint64_t left = end - start_[front_] - head_rows_;
            if (n < left) { head_rows_ += static_cast<std::uint32_t>(n); break; }
            n -= left;
            Line &ln = lines_[front_];
            if (ln.packed && ln.roff + ln.nruns != rbase_ + runs_.size() &&
                ln.off + std::uint64_t{ln.len} * ln.gw != bbase_ + bytes_.size()) {
                // the usual line at the cap: packed, with lines after it in
                // both arenas -- its runs and bytes just become dead (as
                // release would, minus the calls)
                rdead_ += ln.nruns;
                runs_freed_ += ln.nruns;
                bdead_ += std::uint64_t{ln.len} * ln.gw;
                if (hint_roff_ == ln.roff) forget_run();
                ln.packed = false;
                ln.gw = 1;
                ln.nruns = 0;
                ln.skip = 0;
                ln.off = base_ + cells_.size();
                ln.len = 0;
            } else {
                release(ln);
            }
            ++front_;
            head_rows_ = 0;
        }
        if (front_ == lines_.size()) open_ = false;
        if (compact_due()) compact();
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
        ++edit_seq_;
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
            std::uint32_t at = 0, last_at = 0;
            std::int64_t shift = 0;   // cells the edits so far took out (negative: put in)
            do {
                const std::uint32_t take = take_at(cellf, ln.len, at, w_);
                map.emplace_back(id, static_cast<std::uint32_t>(static_cast<std::int64_t>(at) - shift));
                last_at = at;
                const std::uint32_t end = at + take;
                if (end < ln.len && take == w && cell(ln, end - 1).blank() && cell(ln, end).width == 2) {
                    if (end >= 2 && cell(ln, end - 2).width == 2) {
                        edits_.push_back({end - 1, Edit::spacer});
                    } else {
                        edits_.push_back({end - 1, Edit::drop});
                        ++shift;
                    }
                } else if (end < ln.len && take == w && cell(ln, end - 1).width == 2) {
                    // a lead in a soft row's last column (no spacer: a
                    // spilled grid row): the reference gave it one
                    edits_.push_back({end, Edit::insert});
                    --shift;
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
                    const Edit::Kind k = edits_[e].kind;
                    ++e;
                    if (k != Edit::drop) {
                        Cell sp{};
                        sp.pen = cell(ln, i - 1).pen;
                        sp.width = 0;
                        next.push_back(sp);
                    }
                    if (k == Edit::insert) next.push_back(cell(ln, i));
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
        // 0: owned (cells_[off - base_], or packed: bytes_[off - bbase_]);
        // else 1 + its frozen arena's index in chunks_. (An index, so a Line
        // is trivially copyable: the cap's erase of the front is a memmove.)
        std::uint32_t chunk = 0;
        std::uint64_t off = 0;    // owned: virtual offset; in place: slot of the first row
        std::uint64_t roff = 0;   // packed: virtual offset of its first run in runs_
        std::uint32_t len = 0;
        std::uint32_t skip = 0;   // in place: cells of the first slot before the content
        std::uint32_t nruns = 0;  // packed: its style runs
        bool wide = true;         // may hold a width-2 glyph: rows are walked
        bool packed = false;      // owned as a byte a cell plus style runs
        std::uint8_t gw = 1;      // packed: bytes_ a cell (1: Latin-1; 4: a glyph word)
    };
    static_assert(std::is_trivially_copyable_v<Line>);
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
    // recut: at cell `at`, drop it, put a spacer in its place, or put one
    // before it
    struct Edit { std::uint32_t at; enum Kind : std::uint8_t { drop, spacer, insert } kind; };
    std::vector<Edit> edits_;

    [[nodiscard]] Cell cell(const Line &ln, std::uint32_t i) const noexcept {
        if (ln.packed) return packed_cell(ln, find_run(ln, i).first, i);
        if (!ln.chunk) return cells_[static_cast<std::size_t>(ln.off - base_) + i];
        const Frozen &f = frozen(ln);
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
        const std::uint8_t *b = bytes_.data() + (ln.off - bbase_);
        if (ln.gw == 1) c.cp = b[i];
        else unword(load_word(b, i), c);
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
        const Frozen &f = frozen(ln);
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
                if (ln.gw == 1) {
                    for (; i < stop; ++i) {
                        c.cp = b[i];
                        *dst++ = c;
                    }
                } else {
                    for (; i < stop; ++i) {
                        unword(load_word(b, i), c);
                        *dst++ = c;
                    }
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
        const Frozen &f = frozen(ln);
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
        // (a line without wide glyphs -- every packed one -- is plain arithmetic)
        total_ += w_ <= 0 || ln.len == 0 ? 1
                  : ln.wide ? rows_of(ln, w_)
                            : (ln.len + static_cast<std::uint32_t>(w_) - 1) / static_cast<std::uint32_t>(w_);
        lines_.push_back(std::move(ln));
        if (open_) ++edit_seq_;   // the line before was open: its last row no longer is
        open_ = open;
        ++seq_;
        return first_id_ + lines_.size() - 1;
    }
    /// A cell the packed encoding holds exactly: one byte of glyph, single
    /// width, no cluster marks (its pen and link go to the run).
    [[nodiscard]] static bool packable(const Cell &c) noexcept {
        return c.width == 1 && c.marks == 0 && c.cp < 0x100;
    }
    /// A cell a glyph word holds exactly: any code point and width, and a
    /// cluster whose mark index fits nine bits.
    static constexpr std::uint32_t kWordMarks = 1u << 9;
    [[nodiscard]] static bool packable_word(const Cell &c) noexcept {
        return c.cp < 0x200000 && c.marks < kWordMarks;
    }
    [[nodiscard]] static std::uint32_t word_of(const Cell &c) noexcept {
        return static_cast<std::uint32_t>(c.cp) | (static_cast<std::uint32_t>(c.width) << 21) |
               (static_cast<std::uint32_t>(c.marks) << 23);
    }
    static void unword(std::uint32_t w, Cell &c) noexcept {
        c.cp = static_cast<char32_t>(w & 0x1FFFFFu);
        c.width = static_cast<std::uint16_t>((w >> 21) & 3u);
        c.marks = static_cast<std::uint16_t>(w >> 23) & 0x1FFu;
    }
    [[nodiscard]] static std::uint32_t load_word(const std::uint8_t *b, std::uint32_t i) noexcept {
        std::uint32_t w;
        std::memcpy(&w, b + 4 * static_cast<std::size_t>(i), sizeof w);
        return w;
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
    /// A Cell as its three words, and the mask over them that a byte run
    /// ignores: within a run of a byte line, a cell differs from the run's
    /// first only in the low byte of its code point (the rest must match,
    /// so the compare also says the cell packs). One masked 3-word compare
    /// a cell splits the runs, checks the cells and finds their bytes.
    using Words = linelog_detail::Words;
    [[nodiscard]] static Words words(const Cell &x) noexcept {
        Words w;
        std::memcpy(&w, &x, sizeof w);
        return w;
    }
    /// Encode c[0, n) at the end of runs_/bytes_, `gw` bytes a cell,
    /// continuing `last` (the line's last run, if it is the arena's last)
    /// where pen and link match. Else the arenas as they were, and why: the
    /// pen table filled, or a cell fits no byte (gw 1) / no word (gw 4) --
    /// checked as the line is written, so the usual line is read once.
    /// `wide`: set if any cell is not single width (words; a byte is).
    enum class Enc : std::uint8_t { ok, full, unfit };
    [[nodiscard]] Enc encode(const Cell *c, std::uint32_t n, bool merge_last, std::uint32_t gw, bool &wide) {
        const std::size_t r0 = runs_.size(), b0 = bytes_.size();
        const std::uint32_t count0 = merge_last ? runs_.back().count : 0;
        const auto undo = [&](Enc why) {
            runs_.resize(r0);
            if (merge_last) runs_.back().count = count0;
            bytes_.resize(b0);
            return why;
        };
        bytes_.resize(b0 + std::size_t{n} * gw);
        std::uint8_t *b = bytes_.data() + b0;
        if (gw != 1) {
            std::uint32_t bad = 0, widths = 0;
            for (std::uint32_t i = 0; i < n; ++i) {
                const Cell &x = c[i];
                bad |= (static_cast<std::uint32_t>(x.cp) >> 21) | (static_cast<std::uint32_t>(x.marks) >> 9);
                widths |= 1u << x.width;
                const std::uint32_t w = word_of(x);
                std::memcpy(b + 4 * static_cast<std::size_t>(i), &w, sizeof w);
            }
            if (bad != 0) return undo(Enc::unfit);
            wide = wide || (widths & ~2u) != 0;
        }
        // Run by run: a run's cells compare (word-wide) against its first,
        // and only the first is looked up in the pen table. Byte lines write
        // their bytes here too, and a run's first cell is where one that
        // does not pack shows (the masked compare lets none past).
        const bool bytes = gw == 1;
        std::uint32_t i = 0;
        if (merge_last) {
            Run &last = runs_.back();
            Cell k0;   // the run's style, and a byte glyph's width and marks
            k0.cp = 0;
            k0.pen = pens_[last.pen];
            k0.link = last.link;
            const Words k = words(k0);
            if (bytes) {
                i = linelog_detail::byte_run_end(c, 0, n, k, b);
            } else {
                while (i < n && c[i].link == k0.link && c[i].pen == k0.pen) ++i;
            }
            last.count += i;
        }
        while (i < n) {
            const Cell &s = c[i];
            if (bytes && !packable(s)) return undo(Enc::unfit);
            const Words k = words(s);
            std::uint32_t j = i + 1;
            if (bytes) {
                b[i] = static_cast<std::uint8_t>(s.cp);
                j = linelog_detail::byte_run_end(c, j, n, k, b);
            } else {
                while (j < n && c[j].link == s.link && c[j].pen == s.pen) ++j;
            }
            const std::int32_t p = last_pen_ < pens_.size() && pens_[last_pen_] == s.pen ? static_cast<std::int32_t>(last_pen_)
                                                                                         : pen_index(s.pen);
            if (p < 0) return undo(Enc::full);
            runs_.push_back(Run{j - i, static_cast<std::uint16_t>(p), s.link});
            i = j;
        }
        return Enc::ok;
    }
    /// Store c[0, n) as line `ln`'s owned content (ln holds nothing now):
    /// packed (bytes, else glyph words) when every cell packs and the pen
    /// table has room, else raw.
    void put_owned(Line &ln, const Cell *c, std::uint32_t n) {
        chunk_unref(ln.chunk);
        ln.skip = 0;
        ln.len = n;
        ln.packed = false;
        ln.nruns = 0;
        forget_run();
        bool wide = false;
        if (packing_ && n > 0) {
            // bytes first (the usual line); a line that does not fit them
            // is found out where it stops fitting, and tries glyph words.
            // After a word line, the next is likely one too: the plain scan
            // (which stops at the first glyph no byte holds) decides first.
            std::uint32_t gw = last_words_ && !std::all_of(c, c + n, packable) ? 4 : 1;
            // a full pen table gets one garbage collection (if it is mostly
            // garbage: amortised) before the line gives up and goes raw
            for (int attempt = 0; attempt < 2; ++attempt) {
                const std::uint64_t roff = rbase_ + runs_.size(), boff = bbase_ + bytes_.size();
                Enc e = encode(c, n, false, gw, wide);
                if (e == Enc::unfit && gw == 1) {
                    gw = 4;
                    e = encode(c, n, false, gw, wide);
                }
                if (e == Enc::ok) {
                    last_words_ = gw != 1;
                    ln.packed = true;
                    ln.gw = static_cast<std::uint8_t>(gw);
                    ln.off = boff;
                    ln.roff = roff;
                    ln.nruns = static_cast<std::uint32_t>(rbase_ + runs_.size() - roff);
                    ln.wide = wide;   // all single width: rows are plain ceil(len / W); else walked
                    return;
                }
                if (e == Enc::unfit || attempt > 0 || !pens_due()) break;
                compact_packed();
            }
        }
        ln.off = base_ + cells_.size();
        cells_.insert(cells_.end(), c, c + n);
    }
    /// Grow a packed line in place by c[0, n): only when it is last in both
    /// arenas and the cells pack. False leaves it untouched (re-encode it).
    [[nodiscard]] bool append_packed(Line &ln, const Cell *c, std::uint32_t n) {
        if (!packing_ || ln.off + std::uint64_t{ln.len} * ln.gw != bbase_ + bytes_.size() ||
            ln.roff + ln.nruns != rbase_ + runs_.size())
            return false;
        bool wide = false;
        forget_run();
        // (unfit: a byte line given what is no byte -- re-encoded whole, as words)
        if (encode(c, n, ln.nruns > 0, ln.gw, wide) != Enc::ok) return false;
        ln.len += n;
        ln.nruns = static_cast<std::uint32_t>(rbase_ + runs_.size() - ln.roff);
        ln.wide = ln.wide || wide;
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
        if (ln.off + std::uint64_t{ln.len} * ln.gw == bbase_ + bytes_.size())
            bytes_.resize(static_cast<std::size_t>(ln.off - bbase_) + std::size_t{keep} * ln.gw);
        else
            bdead_ += std::uint64_t{ln.len - keep} * ln.gw;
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
        ++edit_seq_;
    }
    void release(Line &ln) {
        if (ln.packed) {
            cut_packed(ln, 0);
            ln.packed = false;
            ln.gw = 1;
        } else if (!ln.chunk) {
            dead_ += ln.len;
        }
        chunk_unref(ln.chunk);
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
            ln.off += std::uint64_t{cut} * ln.gw;
            bdead_ += std::uint64_t{cut} * ln.gw;
        } else {
            ln.off += cut;
            dead_ += cut;
        }
        ln.len -= cut;
        start_[front_] += head_rows_;
        head_rows_ = 0;
        ++seq_;
        ++edit_seq_;
    }
    /// Reclaim dead space once it is half the arena: O(1) amortised.
    /// (compact_due: whether any of it is due, cheap enough for every row)
    [[nodiscard]] bool compact_due() const noexcept {
        return (front_ > 0 && front_ * 2 >= lines_.size()) || dead_ * 2 >= cells_.size() + 1 ||
               rdead_ * 2 >= runs_.size() + 1 || bdead_ * 2 >= bytes_.size() + 1 || pens_.size() >= kMaxPens / 2;
    }
    void compact() {
        if (front_ > 0 && front_ * 2 >= lines_.size()) {
            lines_.erase(lines_.begin(), lines_.begin() + static_cast<std::ptrdiff_t>(front_));
            start_.erase(start_.begin(), start_.begin() + static_cast<std::ptrdiff_t>(front_));
            first_id_ += front_;
            front_ = 0;
        }
        // (lines_[0, front_) are released -- evict_rows did it -- so they
        // hold nothing: no pass over them here, once per evicted row, that
        // was O(history) a line of output at the cap)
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
        bool repen = pens_due();
        if (!runs_due && !repen) return;
        // (lines_[0, front_) are released: packed false, no runs)
        std::uint64_t nr = 0, nby = 0;
        std::uint64_t rmin = rbase_ + runs_.size(), bmin = bbase_ + bytes_.size();
        for (std::size_t i = front_; i < lines_.size(); ++i) {
            const Line &ln = lines_[i];
            if (!ln.packed) continue;
            nr += ln.nruns;
            nby += std::uint64_t{ln.len} * ln.gw;
            rmin = std::min(rmin, ln.roff);
            bmin = std::min(bmin, ln.off);
        }
        // A history at its cap is a FIFO: what died is the front of both
        // arenas, what lives the rest. Then the dead prefix just goes -- the
        // offsets are virtual, so no line moves -- one memmove, no pass.
        const std::size_t rcut = static_cast<std::size_t>(rmin - rbase_), bcut = static_cast<std::size_t>(bmin - bbase_);
        if (!repen && runs_.size() - rcut == nr && bytes_.size() - bcut == nby) {
            runs_.erase(runs_.begin(), runs_.begin() + static_cast<std::ptrdiff_t>(rcut));
            bytes_.erase(bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(bcut));
            rbase_ += rcut;
            bbase_ += bcut;
            rdead_ = bdead_ = 0;
            forget_run();
            if (pens_.size() <= nr + 64) return;
            repen = true;   // most of the pen table is garbage: on to the rebuild
        }
        std::vector<Run> runs;
        std::vector<std::uint8_t> bytes;
        runs.reserve(static_cast<std::size_t>(nr));
        bytes.reserve(static_cast<std::size_t>(nby));
        // The pen table is rebuilt when due, or when much of it is garbage
        // (more pens than live runs: O(live runs), paid for by the pens
        // added since); otherwise the runs keep their pen numbers and move
        // as they are -- the usual case, a handful of pens.
        repen = repen || pens_.size() > nr + 64;
        std::vector<Pen> old_pens;
        if (repen) {
            old_pens = std::move(pens_);
            pens_.clear();
            pen_ix_.clear();
            last_pen_ = 0;
        }
        const std::uint64_t nrb = rbase_ + runs_.size(), nbb = bbase_ + bytes_.size();   // offsets stay unique
        for (std::size_t i = front_; i < lines_.size(); ++i) {
            Line &ln = lines_[i];
            if (!ln.packed) continue;
            const Run *r = runs_.data() + (ln.roff - rbase_);
            const std::uint64_t ro = nrb + runs.size(), bo = nbb + bytes.size();
            if (repen) {
                for (std::uint32_t k = 0; k < ln.nruns; ++k) {
                    // (never full: at most the pens the old table already held)
                    const std::int32_t p = pen_index(old_pens[r[k].pen]);
                    runs.push_back(Run{r[k].count, static_cast<std::uint16_t>(p), r[k].link});
                }
            } else {
                runs.insert(runs.end(), r, r + ln.nruns);
            }
            const std::uint8_t *b = bytes_.data() + (ln.off - bbase_);
            bytes.insert(bytes.end(), b, b + std::size_t{ln.len} * ln.gw);
            ln.roff = ro;
            ln.off = bo;
        }
        runs_ = std::move(runs);
        bytes_ = std::move(bytes);
        rbase_ = nrb;
        bbase_ = nbb;
        rdead_ = bdead_ = 0;
        if (repen) {
            live_pens_ = pens_.size();
            live_runs_ = runs_.size();
            runs_freed_ = 0;
        }
        forget_run();
    }
    void dirty() { ++seq_; ++edit_seq_; if (w_ > 0) set_width(w_); }

    std::vector<Line> lines_;
    // The frozen arenas in-place lines read, each with the count of lines
    // on it (a slot whose count drops to 0 lets its arena go, and is reused).
    struct ChunkRef {
        FrozenPtr p;
        std::uint32_t refs = 0;
    };
    std::vector<ChunkRef> chunks_;
    std::vector<std::uint32_t> free_chunks_;
    [[nodiscard]] std::uint32_t chunk_ref(const FrozenPtr &f) {
        for (std::size_t i = 0; i < chunks_.size(); ++i)
            if (chunks_[i].refs > 0 && chunks_[i].p == f) { ++chunks_[i].refs; return static_cast<std::uint32_t>(i) + 1; }
        std::uint32_t i;
        if (!free_chunks_.empty()) { i = free_chunks_.back(); free_chunks_.pop_back(); }
        else { i = static_cast<std::uint32_t>(chunks_.size()); chunks_.emplace_back(); }
        chunks_[i] = ChunkRef{f, 1};
        return i + 1;
    }
    void chunk_unref(std::uint32_t &c) noexcept {
        if (c == 0) return;
        ChunkRef &r = chunks_[c - 1];
        if (--r.refs == 0) { r.p.reset(); free_chunks_.push_back(c - 1); }
        c = 0;
    }
    [[nodiscard]] const Frozen &frozen(const Line &ln) const noexcept { return *chunks_[ln.chunk - 1].p; }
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
    bool last_words_ = false;            // the last line packed was glyph words (put_owned's guess)
    bool open_ = false;                  // the last line soft-wraps into what follows
    std::int32_t w_ = 0;
    std::uint64_t seq_ = 0;
    std::uint64_t edit_seq_ = 0;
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
