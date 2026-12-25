// SPDX-License-Identifier: MIT
//
// toe::term::vt_snapshot (include/toe/term/snapshot.hpp).

#include "toe/term/snapshot.hpp"

#include <optional>

#include "toe/term/pack.hpp"
#include "toe/term/paint.hpp"
#include "toe/term/restore.hpp"

namespace toe::term {

namespace {

void number(std::string &out, long v) { out += std::to_string(v); }

/// OSC title: ST-terminated, control bytes dropped (they would end it early).
void title(std::string &out, int which, const std::string &t) {
    out += "\x1b]";
    number(out, which);
    out.push_back(';');
    for (const char c : t)
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) out.push_back(c);
    out += "\x1b\\";
}

/// History and the live screen of `s`, as lines: the terminal scrolls the
/// ones above the screen into its own history, exactly as many as `s` holds
/// (or the newest `history` of them).
void lines(std::string &out, const Screen &s, std::size_t history) {
    const std::int64_t live_top = s.viewport_to_abs(0) + s.scroll_offset();
    const std::int64_t first = static_cast<std::uint64_t>(live_top) > history ? live_top - static_cast<std::int64_t>(history) : 0;
    paint_lines(out, s, first, live_top + s.size().rows);
}

}  // namespace

std::string vt_snapshot(const Model &m) { return vt_snapshot(m, static_cast<std::size_t>(-1)); }

std::string vt_snapshot(const Model &m, std::size_t history) {
    const Screen &s = m.screen;
    std::string out;
    out.reserve(static_cast<std::size_t>(s.size().cols) * static_cast<std::size_t>(s.size().rows) * 2);

    if (s.on_alt_screen()) {
        // The primary screen, as it will be when the program leaves: a copy
        // of the model (pack/unpack is exact), left the way the program would.
        std::optional<Model> under;
        under.emplace(m.cfg, s.size());
        if (unpack(*under, pack(m))) {
            (void)feed_output(*under, "\x1b[?1049l");
            lines(out, under->screen, history);
            // where the program found the cursor: ?1049h saves it, ?1049l restores it
            place_cursor(out, under->screen);
        }
        out += "\x1b[?1049h";   // save the cursor, enter the (cleared) alternate screen
        paint_rows(out, s, 0, s.size().rows - 1);
    } else {
        lines(out, s, history);
    }

    const Screen::CursorState st = s.cursor_state();
    if (st.top != 0 || st.bottom != s.size().rows - 1) {   // DECSTBM (homes the cursor: placed below)
        out += "\x1b[";
        number(out, st.top + 1);
        out.push_back(';');
        number(out, st.bottom + 1);
        out.push_back('r');
    }
    if (s.reverse_video()) out += "\x1b[?5h";
    paint_modes(out, s);
    paint_restore(out, m);   // colours, keyboard stack, tab stops, progress, command marks
    if (!s.window_title().empty()) title(out, 2, s.window_title());
    if (!s.icon_title().empty() && s.icon_title() != s.window_title()) title(out, 1, s.icon_title());
    if (!m.working_dir.empty()) title(out, 7, m.working_dir);   // where the shell is (OSC 7): a host titles tabs by it
    // last: DECAWM off would stop paint_cursor_state re-creating a pending wrap
    paint_cursor_state(out, s);
    if (!st.autowrap) out += "\x1b[?7l";
    return out;
}

}  // namespace toe::term
