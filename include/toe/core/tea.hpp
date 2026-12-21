// SPDX-License-Identifier: MIT
//
// The Elm Architecture, in C++.
//
// toe's terminal core is a pure state machine. Nothing in the model performs
// I/O directly; instead, every side effect is *reified as data* — a value of
// the `Cmd` sum type below — and returned from the pure `update` function. A
// thin Runtime (the only impure code in the library) interprets those Cmds:
// writing to the PTY, setting the clipboard, retitling the window, ringing the
// bell. Symmetrically, every input to the system — a keypress, a chunk of
// child output, a resize, the child exiting — is a value of the `Msg` sum type.
//
//     update : (Model, Msg) -> (Model, [Cmd])      // pure, total, testable
//     view   : Model -> Scene                       // pure
//     Runtime executes [Cmd] and produces the next [Msg]
//
// This makes the terminal trivially testable (assert on the returned Cmds, no
// mocks), makes effects auditable (they're a closed list), and localizes all
// impurity to one interpreter.

#ifndef TOE_CORE_TEA_HPP
#define TOE_CORE_TEA_HPP

#include <cstdint>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "toe/core/types.hpp"
#include "toe/input.hpp"

namespace toe {

// ===========================================================================
// Cmd — effects, as data. Produced by `update`, interpreted by the Runtime.
// ===========================================================================

// Write raw bytes to the child process (query replies, key input, pastes).
struct WriteChild {
    std::string bytes;
};

// Set the OS clipboard (from OSC 52 or an explicit copy).
struct SetClipboard {
    std::string text;
};

// Set the window/toplevel title (from OSC 0/2).
struct SetTitle {
    std::string title;
};

// Resize the child's PTY to a new cell grid (after a window resize).
// When `requested` is true the PROGRAM asked for this size (XTWINOPS 8,
// DECCOLM, DECSLPP, DECSNLS...): the model has already been resized, as a
// real terminal would before reading the next byte, and the host should
// resize its window and the pty to match.
struct ResizePty {
    Extent size;
    bool requested = false;
};

// Ring the terminal bell (BEL / audible or visual).
struct RingBell {};

// The child has requested the terminal quit / the session should end.
struct Quit {
    int code = 0;
};

// A window-manager request from the program (XTWINOPS): the host honours it
// if it can. Resizes arrive as ResizePty; the model already reflects the
// state it asked for (iconified, position), so reports stay coherent.
struct WindowOp {
    enum class Kind : std::uint8_t { iconify, deiconify, move, raise, lower, refresh, maximize, restore, fullscreen } kind{};
    std::int32_t x = 0, y = 0; // move: pixel position
};

// A desktop notification the program asked for: OSC 9 (iTerm2's), OSC 777 ;
// notify (urxvt's, foot's, Ghostty's) or OSC 99 (kitty's: ids, chunks,
// urgency, when to show). Plain text (C0 controls removed); a notification
// without a title has its body as the title.
struct Notify {
    std::string title, body;
    // OSC 99 i=: a later notification with the same id replaces this one
    // ("": never replaced), and `close` closes it
    std::string id;
    enum class When : std::uint8_t { always, unfocused, invisible };
    When when = When::always;   // show only if the window is unfocused / unfocused and hidden
    std::uint8_t urgency = 1;   // 0 low, 1 normal, 2 critical
    bool close = false;         // close notification `id`: nothing to show
    std::int32_t expire_ms = -1;   // -1: the OS's policy; 0: never; else after this long
};

// The program's progress (OSC 9 ; 4: ConEmu's, Windows Terminal's, Ghostty's),
// for the tab or the taskbar. `none` takes it away.
struct Progress {
    enum class State : std::uint8_t { none, normal, error, indeterminate, paused };
    State state = State::none;
    std::uint8_t percent = 0;   // 0..100 (normal, error and paused may carry one)
    friend bool operator==(const Progress &, const Progress &) = default;
};

// The program asks for the clipboard: an OSC 52 query, or an OSC 5522 read
// (any MIME type). Only for a host that answers them itself
// (term::Config::clipboard_host); it replies with the builders in
// toe/term/clipboard.hpp, or refuses.
struct ClipboardRead {
    bool kitty = false;               // OSC 5522 (else OSC 52: text)
    std::string targets;              // OSC 52: the targets asked ("c", "s0", "p" ...), sent back
    std::vector<std::string> mimes;   // OSC 5522: the types wanted; just ".": which types there are
    bool primary = false;             // the primary selection (loc=primary, OSC 52 "p")
    std::string id;                   // OSC 5522: sent back unchanged (a multiplexer's)
    std::string pw, name;             // OSC 5522: a password and the name it comes with (decoded)
    bool bel = false;                 // OSC 52: the query ended in BEL, so does the reply
};

// The program puts data on the clipboard, every type at once (OSC 5522
// write: decoded, checked, whole). The host replies osc5522_status DONE,
// or an error.
struct ClipboardWrite {
    std::vector<std::pair<std::string, std::string>> items;     // mime -> bytes
    std::vector<std::pair<std::string, std::string>> aliases;   // alias mime -> the item it names
    bool primary = false;
    std::string id, pw, name;
};

// The closed set of effects. Adding a new kind of side effect means adding a
// variant here and a case in the Runtime — the compiler enforces completeness.
using Cmd = std::variant<WriteChild, SetClipboard, SetTitle, ResizePty, RingBell, Quit, WindowOp, Notify, Progress,
                         ClipboardRead, ClipboardWrite>;

// A batch of effects returned from one update step (often empty).
using Cmds = std::vector<Cmd>;

// ===========================================================================
// Msg — inputs, as data. Everything that can drive a state transition.
// ===========================================================================

// A chunk of bytes read from the child (its output stream).
struct ChildOutput {
    std::string bytes;
};

// The child process exited.
struct ChildExited {
    int code = 0;
};

// A key the host translated from its windowing layer.
struct Key {
    KeyEvent event;
};

// Pasted / IME-committed UTF-8 text.
struct Paste {
    std::string text;
};

// The drawable was resized (host reports the new pixel size; the runtime maps
// it to a cell grid via the font metrics).
struct Resized {
    PixelSize pixels;
};

// --- pointer messages ---
enum class Button { left, middle, right };

struct MouseDown {
    Button button;
    std::int32_t x, y; // pixels
    int click_count;
    Modifiers mods;
};
struct MouseUp {
    Button button;
    std::int32_t x, y;
    Modifiers mods;
};
struct MouseDrag {
    std::int32_t x, y;
};
struct MouseWheel {
    std::int32_t dy; // +1 = up
};

// Wall-clock tick, for cursor blink and other time-driven state.
struct Tick {
    std::uint64_t millis = 0;
};

using Msg = std::variant<ChildOutput, ChildExited, Key, Paste, Resized, MouseDown, MouseUp,
                         MouseDrag, MouseWheel, Tick>;

} // namespace toe

#endif // TOE_CORE_TEA_HPP
