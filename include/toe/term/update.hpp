// SPDX-License-Identifier: MIT
//
// The pure core of the terminal, in Elm-Architecture form.
//
// `Model` is all the terminal's state (the grid Screen + the config-derived
// palette needed to answer colour queries). `update(Model&, Msg) -> Cmds` is
// the one pure transition function: it never touches the PTY, clipboard,
// window or clock — it only mutates the model and *returns* the effects it
// wants performed, as a list of Cmd values. The Runtime (terminal.cpp) is the
// sole interpreter of those Cmds.
//
// Purity here is what made the query-reply and cursor bugs tractable: the
// terminal's response to any byte stream is now `update(model, ChildOutput{…})`
// returning a deterministic `Cmds` we can assert on directly.

#ifndef TOE_TERM_UPDATE_HPP
#define TOE_TERM_UPDATE_HPP

#include <map>
#include <string>
#include <cstdint>

#include "toe/core/tea.hpp"
#include "toe/term/clipboard.hpp"
#include "toe/core/types.hpp"
#include "toe/term/command_log.hpp"
#include "toe/term/palette.hpp"
#include "toe/term/sbquery.hpp"
#include "toe/term/screen.hpp"
#include "toe/vt/parser.hpp"

namespace toe::term {

// What the reducer needs to know about terminal semantics. Everything here is
// consulted while folding bytes into the model — nothing about fonts, windows
// or input policy, which are the host's business.
struct Config {
    // The default fg/bg, used to answer OSC 10/11/12 colour queries and to
    // seed the palette.
    Rgb default_fg = rgb(220, 220, 220);
    Rgb default_bg = rgb(23, 23, 28);
    // Extra codepoints (UTF-8) that count as part of a word for word-wise
    // selection, beyond the built-in alnum + path/URL set.
    std::string word_separators{};
    // Scrollback lines retained above the visible grid.
    int scrollback_lines = 10000;
    // On a resize at a prompt, crop the prompt's rows instead of rewrapping
    // them -- for shells that repaint by counting rows up from the cursor
    // (zsh, bash). Off for a shell that leaves reflow to the terminal (fish
    // with fish_handle_reflow 0): then the prompt rewraps like any text.
    bool protect_prompt_on_resize = true;
    // On a resize while an inline program redraws a live region in place
    // (a spinner, a progress list, an agent's input box: it moves the cursor
    // UP over its last frame and draws the next), crop that region's rows
    // instead of rewrapping them. It repaints on SIGWINCH by moving up the
    // rows IT drew; rewrapped, each of its full-width rows became two and
    // every frame of a drag left the extra rows behind as stale copies.
    bool crop_live_region_on_resize = true;
    // On a resize that leaves the screen room to spare (taller, or wider so
    // the lines need fewer rows), bring history rows DOWN into it, so the
    // screen stays full (kitty, foot). Off for a pty that repaints the whole
    // viewport from its own buffer after every resize (Windows ConPTY): it
    // paints over whatever was pulled down, and those history lines were
    // gone -- a window drag lost ~100 lines. Off: history stays history.
    bool pull_history_on_resize = true;
    // Seed for the DEC 2034 session tokens. The reducer never reads the OS
    // for randomness; a host that exposes 2034 to untrusted programs seeds
    // this from the OS once, when it makes the Model.
    std::uint64_t entropy = 0;
    // OSC 52 "?" (read the selection back): answer from the selections the
    // program itself set. A host that owns a real clipboard and wants to
    // expose it (or refuse) turns this off and answers the query itself.
    bool answer_clipboard_queries = true;
    // The host owns a real clipboard and answers for it (toe/term/clipboard.hpp):
    // an OSC 52 query, an OSC 5522 read or write come out as ClipboardRead /
    // ClipboardWrite effects for it to grant or refuse, and mode 5522 (paste
    // events) is recognised. Overrides answer_clipboard_queries.
    bool clipboard_host = false;
    // OSC 22 pointer shapes the host can show (by name: CSS, or xterm's X11
    // aliases). Unset: every name is taken (and queries answer 1).
    bool (*pointer_known)(std::string_view) = nullptr;
    // Programs may ask the terminal to resize (XTWINOPS 4/8/9/10, DECSLPP,
    // DECSNLS, DECSCPP, DECCOLM). A host that can't resize on request (a
    // multiplexer, a tiled window) turns this off; the request is then
    // ignored, as xterm does when allowWindowOps is false.
    bool allow_resize_requests = true;
};

// Decode UTF-8 to codepoints, skipping malformed bytes rather than failing: a
// bad character in a config string must never break word selection.
[[nodiscard]] std::u32string decode_utf8(std::string_view utf8);

// The terminal Model: pure state. No I/O handles live here.
struct Model {
    Config cfg;
    Screen screen;
    vt::Parser parser;
    std::string title{"toe"};
    // OSC 7: the child's reported working directory, as a file:// URI or path.
    // Empty until the shell reports one. A host uses it to open new tabs there.
    std::string working_dir{};
    // OSC 52 selections the program set, base64, by target (s p q c 0-7).
    std::map<char, std::string> selections{};
    // OSC 5522: a write still arriving (Config::clipboard_host).
    ClipboardWriting clip_write{};
    // OSC 9 ; 4: the program's progress, as last reported (also sent as a
    // Progress effect whenever it changes).
    Progress progress{};
    // OSC 99 notifications still arriving in chunks (d=0), by id.
    std::map<std::string, Notify> notify_pending{};
    // OSC 133 shell integration: the semantic zone the cursor is currently in.
    // A host can use prompt marks to implement jump-to-previous-prompt, and the
    // command zone to time command duration.
    enum class ShellZone : std::uint8_t { unknown, prompt, command, output };
    ShellZone shell_zone{ShellZone::unknown};

    // The live region an inline program redraws in place (see
    // Config::crop_live_region_on_resize), in screen lines (pushed_rows() +
    // row: a line keeps its number as the screen scrolls). A run is one climb
    // of the cursor: `top`, the highest line it reached; `from`, where it
    // began; `low`, the lowest line reached since. A redraw is a climb to its
    // first row (and maybe a second, after it, to park the cursor at an input
    // caret: the region is the higher of the two). A program that went on
    // more than a couple of lines below `from` is streaming new output, not
    // redrawing: no region. top -1: none.
    struct LiveRun { std::int64_t top = -1, from = -1, low = -1; };
    struct LiveRegion { LiveRun last{}, prev{}; bool rising = false; };
    LiveRegion live{};

    // Structured record of shell commands, folded from OSC 133/7 marks: each
    // block carries its prompt/input/output/end rows (absolute), exit code,
    // cwd and timing. This is the substrate for the DEC 2034 Semantic Block
    // Query, a host block UI, and agent read-out. `commands.zone()` is the
    // authoritative live zone (shell_zone mirrors it for back-compat).
    CommandLog commands{};

    // DEC 2034 Semantic Block Query session state (token + enabled flag). The
    // JSON-over-DCS agent read-out of `commands`.
    SemanticBlockQuery sbquery;

    explicit Model(Config c, Extent grid) : cfg(std::move(c)), screen(grid), sbquery(cfg.entropy) {
        if (cfg.scrollback_lines >= 0)
            screen.set_max_history(static_cast<std::size_t>(cfg.scrollback_lines));
        screen.set_pull_history_on_resize(cfg.pull_history_on_resize);
        screen.set_clipboard_capable(cfg.clipboard_host);
        if (!cfg.word_separators.empty())
            screen.set_word_separators_extra(decode_utf8(cfg.word_separators));
        // Seed the live palette so a colour query before any OSC reports the
        // configured defaults rather than the built-in ones.
        screen.set_default_palette_colors(cfg.default_fg, cfg.default_bg);
    }
};

// Fold a chunk of child output into the model, returning the effects it
// demands (query replies as WriteChild, OSC-0/2 as SetTitle, OSC-52 as
// SetClipboard, colour-query replies, bells). Pure: the model is the only
// thing mutated; everything else is returned data.
//
// `now_ms` is when the chunk arrived, on the host's wall clock (ms since the
// unix epoch): command blocks (OSC 133 C/D) are timed in it. Time is an
// argument, not something the reducer reads, so the same bytes at the same
// time always fold to the same model. 0 (tests) times every command as 0 ms.
[[nodiscard]] Cmds feed_output(Model &m, std::string_view bytes, std::int64_t now_ms = 0);

// Resize the terminal. Everything a resize must keep consistent, in one
// place: the screen rewraps (protecting the prompt being edited when shell
// integration says the cursor is at one), and the command log's absolute
// rows follow the rewrap. Hosts call THIS, not Screen::resize.
void resize(Model &m, Extent size);

} // namespace toe::term

#endif // TOE_TERM_UPDATE_HPP
