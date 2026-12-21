// SPDX-License-Identifier: MIT
//
// The clipboard, asked for and given by the program: OSC 52 (text, xterm's)
// and OSC 5522 (kitty's: any MIME type, images and files included, with
// passwords and paste events -- https://sw.kovidgoyal.net/kitty/clipboard/,
// https://rockorager.dev/misc/bracketed-paste-mime/).
//
// The reducer only PARSES: a read becomes a ClipboardRead effect, a finished
// write a ClipboardWrite, and the host -- which owns the real clipboard, and
// decides what a program may see -- answers with the reply builders below.
// That is the whole contract for a host with Config::clipboard_host on:
//
//   ClipboardRead r     ->  write osc52_reply / osc5522_read_reply (or a refusal)
//   ClipboardWrite w    ->  put w.items on the clipboard, write osc5522_status(DONE)
//   a paste key, mode 5522 set  ->  write osc5522_paste_event (the types + a one-time password)
//
// Off (the default), OSC 52 queries are answered from what the program
// itself stored and OSC 5522 is not recognised: a terminal that cannot
// reach a clipboard does not claim to.

#ifndef TOE_TERM_CLIPBOARD_HPP
#define TOE_TERM_CLIPBOARD_HPP

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "toe/core/tea.hpp"

namespace toe::term {

struct Model;

// OSC 5522 into the model (the reducer's; `d` is what follows "5522;"):
// reads and finished writes out as effects, errors answered in place.
void clipboard_osc_5522(Model &m, std::string_view d, Cmds &out);

// A write in progress (OSC 5522 type=write, then wdata packets, then an
// empty wdata). Its base64 is kept as it comes, per type, and decoded
// strictly at the end: the spec lets one type's data split anywhere.
struct ClipboardWriting {
    bool open = false;
    bool primary = false;
    std::string id, pw, name;
    std::vector<std::pair<std::string, std::string>> items;     // mime -> base64, in order
    std::vector<std::pair<std::string, std::string>> aliases;   // alias -> target mime
    std::size_t bytes = 0;                                      // base64 held so far
};

// The most one write may carry. The spec asks for at least 64 MB.
inline constexpr std::size_t kClipboardWriteMax = std::size_t{96} << 20;

// Strict base64 (RFC 4648 §4, padding required, nothing outside the
// alphabet): false, and `out` untouched, for anything else.
[[nodiscard]] bool decode_base64_strict(std::string_view in, std::string &out);
[[nodiscard]] std::string base64(std::string_view bytes);

// An OSC 5522 id, as the spec allows it back: [a-zA-Z0-9-_+.] only.
[[nodiscard]] std::string clipboard_id(std::string_view raw);

// ── replies ─────────────────────────────────────────────────────────────

// OSC 52 ; targets ; base64 -- what an OSC 52 query gets (empty `bytes`:
// "nothing", which is also how to refuse one without saying why).
[[nodiscard]] std::string osc52_reply(std::string_view targets, std::string_view bytes, bool bel);

// OSC 5522 ; type=<type>:status=<status>[:id=] -- OK, DONE, or an error
// (EPERM, ENOSYS, EBUSY, EINVAL, EIO, EFBIG).
[[nodiscard]] std::string osc5522_status(std::string_view type, std::string_view status, std::string_view id = {});

// A whole read answer: OK, every type's data in chunks of 4096 bytes
// (before base64), DONE.
[[nodiscard]] std::string osc5522_read_reply(const std::vector<std::pair<std::string, std::string>> &items,
                                             std::string_view id = {});

// The types on the clipboard (a read of "."): OK, one DATA packet for
// mime "." whose payload is the space-separated list, DONE.
[[nodiscard]] std::string osc5522_list_reply(const std::vector<std::string> &mimes, std::string_view id = {},
                                             std::string_view pw = {}, bool primary = false);

// A paste, as mode 5522 delivers it instead of bracketed text: the types,
// with a one-time password that lets the program read them unasked.
[[nodiscard]] inline std::string osc5522_paste_event(const std::vector<std::string> &mimes, std::string_view pw,
                                                     bool primary = false) {
    return osc5522_list_reply(mimes, {}, pw, primary);
}

} // namespace toe::term

#endif // TOE_TERM_CLIPBOARD_HPP
