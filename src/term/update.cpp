// SPDX-License-Identifier: MIT
//
// The pure terminal reducer. See update.hpp. This translation unit performs no
// I/O; it only mutates the Model and returns Cmds.

#include "toe/term/update.hpp"
#include "toe/term/restore.hpp"

#include "toe/term/palette.hpp"
#include "toe/term/xcolor.hpp"

#include <cctype>
#include <charconv>
#include <cstdio>
#include <optional>
#include <vector>

namespace toe::term {

// Decode UTF-8 into codepoints. Malformed bytes are skipped rather than
// rejected — a bad config char must never break word selection.
std::u32string decode_utf8(std::string_view utf8) {
    std::u32string cps;
    for (std::size_t i = 0; i < utf8.size();) {
        const auto b0 = static_cast<unsigned char>(utf8[i]);
        char32_t cp = 0;
        int n = 1;
        if (b0 < 0x80) { cp = b0; n = 1; }
        else if ((b0 >> 5) == 0x6) { cp = b0 & 0x1F; n = 2; }
        else if ((b0 >> 4) == 0xE) { cp = b0 & 0x0F; n = 3; }
        else if ((b0 >> 3) == 0x1E) { cp = b0 & 0x07; n = 4; }
        else { ++i; continue; } // stray continuation / invalid lead
        if (i + static_cast<std::size_t>(n) > utf8.size()) break;
        bool ok = true;
        for (int k = 1; k < n; ++k) {
            const auto bc = static_cast<unsigned char>(utf8[i + static_cast<std::size_t>(k)]);
            if ((bc >> 6) != 0x2) { ok = false; break; }
            cp = (cp << 6) | (bc & 0x3F);
        }
        if (ok) cps.push_back(cp);
        i += static_cast<std::size_t>(n);
    }
    return cps;
}

namespace {

// The cursor's ABSOLUTE row (0 == oldest history row), where a shell-integration
// mark lands. CommandBlocks store absolute rows so they track content as it
// scrolls into history.
std::int64_t cursor_abs_row(const Model &m) {
    return static_cast<std::int64_t>(m.screen.history_rows()) + m.screen.cursor().row.get();
}

// The cursor's screen line: pushed_rows() + row, which holds still as the
// screen scrolls (an absolute row stops counting once history is full).
std::int64_t cursor_line(const Model &m) {
    return static_cast<std::int64_t>(m.screen.pushed_rows()) + m.screen.cursor().row.get();
}

// How far below where its redraw began a program may go and still be
// redrawing (a line or two of its own output above the region): past it, it
// is streaming, and its rows are text to rewrap.
constexpr std::int64_t kLiveSlack = 2;

// Model::live after one action moved the cursor from screen line `before`.
void note_motion(Model &m, std::int64_t before) {
    auto &L = m.live;
    if (m.screen.on_alt_screen()) { L = {}; return; }
    const std::int64_t now = cursor_line(m);
    if (now < before) {
        if (L.rising) L.last.top = std::min(L.last.top, now);   // the same climb
        else { L.prev = L.last; L.last = {now, before, before}; L.rising = true; }
    } else if (now > before) {
        L.rising = false;
        if (L.last.top >= 0) L.last.low = std::max(L.last.low, now);
    }
}

// The top line of the region a program is redrawing in place, or -1.
std::int64_t live_top(const Model::LiveRegion &L) {
    const auto redrawing = [](const Model::LiveRun &r) { return r.top >= 0 && r.low <= r.from + kLiveSlack; };
    if (!redrawing(L.last)) return -1;
    // a climb just before it, in the same frame (it began where that one's
    // drawing ended): the frame's top, the last climb an input caret's
    const bool pair = redrawing(L.prev) && L.last.from >= L.prev.low - kLiveSlack && L.last.from <= L.prev.low + kLiveSlack;
    return pair ? std::min(L.last.top, L.prev.top) : L.last.top;
}


// Parse an X11 colour spec into Rgb: exactly the forms xterm accepts, via
// the Xlib port (names, #hex, rgb:, rgbi:, CIE spaces, TekHVC).
std::optional<Rgb> parse_color_spec(std::string_view s) {
    auto c = parse_x_color(s);
    if (!c) return std::nullopt;
    return Rgb{static_cast<std::uint8_t>(c->r >> 8), static_cast<std::uint8_t>(c->g >> 8),
               static_cast<std::uint8_t>(c->b >> 8)};
}

// "rgb:RRRR/GGGG/BBBB" for an 8-bit colour, as xterm reports it.
std::string rgb_report(Rgb c) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "rgb:%02x%02x/%02x%02x/%02x%02x", c.r, c.r, c.g, c.g, c.b, c.b);
    return buf;
}

bool parse_uint(std::string_view s, int &out) {
    if (s.empty() || s.size() > 6) return false;
    int v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

// The xterm colour OSCs (misc.c do_osc / ChangeAnsiColorRequest /
// ChangeColorsRequest / Reset*). Returns false when `d` isn't one of them.
//   4 ; c ; spec ...   palette (c >= 256: special colour c-256)
//   5 ; c ; spec ...   special colour c (0 bold 1 underline 2 blink 3 reverse 4 italic)
//   10..19 ; spec ...  dynamic colours; extra specs chain to the next number
//   104 [; c ...]      reset palette; 105 [; c ...] reset specials
//   110..119           reset that dynamic colour
bool handle_color_osc(Model &m, std::string_view d, Cmds &out, bool bel) {
    const auto semi = d.find(';');
    int code = 0;
    if (!parse_uint(d.substr(0, semi), code)) return false;
    std::string_view rest = semi == std::string_view::npos ? std::string_view{} : d.substr(semi + 1);
    const char *end = bel ? "\a" : "\x1b\\";
    using T = term::Screen::ColorEdit::Target;
    const auto &pal = m.screen.palette();
    constexpr int kAnsi = 256;

    // "c;spec;c;spec..." pairs. Stops at the first error, like xterm.
    const auto pairs = [&](int base_osc) {
        std::string reply;
        while (!rest.empty()) {
            const auto s1 = rest.find(';');
            if (s1 == std::string_view::npos) break;
            int c;
            if (!parse_uint(rest.substr(0, s1), c)) break;
            rest.remove_prefix(s1 + 1);
            const auto s2 = rest.find(';');
            const std::string_view spec = rest.substr(0, s2);
            rest = s2 == std::string_view::npos ? std::string_view{} : rest.substr(s2 + 1);
            // OSC 4 indices 256..260 are the specials; OSC 5 indices are 0-based.
            const int special = base_osc == 5 ? c : c - kAnsi;
            const bool is_special = base_osc == 5 || c >= kAnsi;
            if (is_special && (special < 0 || special >= Palette::kSpecials)) break;
            if (!is_special && c >= kAnsi) break;
            if (spec == "?") {
                const Rgb col = is_special ? pal.special(special) : pal.by_index(static_cast<std::uint8_t>(c));
                reply += "\x1b]" + std::to_string(base_osc) + ';' + std::to_string(c) + ';' + rgb_report(col) + end;
            } else if (auto rgb = parse_color_spec(spec)) {
                if (is_special) m.screen.edit_color({T::special, static_cast<std::uint8_t>(special), false, *rgb});
                else m.screen.edit_color({T::index, static_cast<std::uint8_t>(c), false, *rgb});
            } else {
                break; // a bad spec ends the list
            }
        }
        if (!reply.empty()) out.emplace_back(WriteChild{std::move(reply)});
    };

    // "104;c;c" / "105;c": reset listed (or all, when none).
    const auto resets = [&](bool special) {
        if (rest.empty()) {
            if (special) {
                for (int i = 0; i < Palette::kSpecials; ++i)
                    m.screen.edit_color({T::special, static_cast<std::uint8_t>(i), true, {}});
            } else {
                m.screen.reset_all_palette();
            }
            return;
        }
        while (!rest.empty()) {
            const auto s1 = rest.find(';');
            int c;
            if (parse_uint(rest.substr(0, s1), c)) {
                if (special && c < Palette::kSpecials) m.screen.edit_color({T::special, static_cast<std::uint8_t>(c), true, {}});
                else if (!special && c < kAnsi) m.screen.edit_color({T::index, static_cast<std::uint8_t>(c), true, {}});
                else if (!special && c < kAnsi + Palette::kSpecials)
                    m.screen.edit_color({T::special, static_cast<std::uint8_t>(c - kAnsi), true, {}});
            }
            if (s1 == std::string_view::npos) break;
            rest.remove_prefix(s1 + 1);
        }
    };

    const auto dyn_target = [](int osc) -> std::pair<T, std::uint8_t> {
        if (osc == 10) return {T::fg, std::uint8_t{0}};
        if (osc == 11) return {T::bg, std::uint8_t{0}};
        if (osc == 12) return {T::cursor, std::uint8_t{0}};
        return {T::dynamic, static_cast<std::uint8_t>(osc)};
    };

    if (code == 4) {
        pairs(4);
    } else if (code == 5) {
        pairs(5);
    } else if (code >= 10 && code <= 19) {
        // Each spec applies to the next dynamic colour in turn (xterm).
        std::string reply;
        for (int osc = code; osc <= 19 && !rest.empty(); ++osc) {
            const auto s1 = rest.find(';');
            const std::string_view spec = rest.substr(0, s1);
            rest = s1 == std::string_view::npos ? std::string_view{} : rest.substr(s1 + 1);
            if (spec.empty()) continue;
            if (spec == "?") {
                reply += "\x1b]" + std::to_string(osc) + ';' + rgb_report(pal.dynamic(osc)) + end;
            } else if (auto rgb = parse_color_spec(spec)) {
                const auto [t, i] = dyn_target(osc);
                m.screen.edit_color({t, i, false, *rgb});
            }
        }
        if (!reply.empty()) out.emplace_back(WriteChild{std::move(reply)});
    } else if (code == 104) {
        resets(false);
    } else if (code == 105) {
        resets(true);
    } else if (code >= 110 && code <= 119) {
        const auto [t, i] = dyn_target(code - 100);
        m.screen.edit_color({t, i, true, {}});
    } else {
        return false;
    }
    return true;
}

// Base64 decode for OSC 52 clipboard set. Invalid characters are skipped.
std::string decode_base64(std::string_view in) {
    auto val = [](char ch) -> int {
        if (ch >= 'A' && ch <= 'Z') return ch - 'A';
        if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
        if (ch >= '0' && ch <= '9') return ch - '0' + 52;
        if (ch == '+') return 62;
        if (ch == '/') return 63;
        return -1;
    };
    std::string out;
    int buf = 0, bits = 0;
    for (char ch : in) {
        if (ch == '=') break;
        const int v = val(ch);
        if (v < 0) continue;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    return out;
}

// Base64 decode for OSC 52 clipboard set. Invalid characters are skipped.
std::string decode_base64(std::string_view in);

std::string encode_base64(std::string_view in) {
    static constexpr char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    std::size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const unsigned v = (unsigned{static_cast<unsigned char>(in[i])} << 16) | (unsigned{static_cast<unsigned char>(in[i + 1])} << 8) |
                           unsigned{static_cast<unsigned char>(in[i + 2])};
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += k[(v >> 6) & 63]; out += k[v & 63];
    }
    if (i + 1 == in.size()) {
        const unsigned v = unsigned{static_cast<unsigned char>(in[i])} << 16;
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == in.size()) {
        const unsigned v = (unsigned{static_cast<unsigned char>(in[i])} << 16) | (unsigned{static_cast<unsigned char>(in[i + 1])} << 8);
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += k[(v >> 6) & 63]; out += '=';
    }
    return out;
}

// Handle one OSC string, appending any effects. OSC is handled here (not in
// Screen) because colour replies need the Model's configured palette.

// Notification text is plain text: C0 controls (and DEL) go, and it is
// capped (a program can send a lot; a notification shows a few lines).
constexpr std::size_t kNotifyCap = 4096;
void append_text(std::string &to, std::string_view s) {
    for (const char ch : s) {
        if (to.size() >= kNotifyCap) break;
        const auto u = static_cast<unsigned char>(ch);
        if (u < 0x20 || u == 0x7f) continue;
        to += ch;
    }
}
void emit_notify(Notify n, Cmds &out) {
    if (n.title.empty()) std::swap(n.title, n.body);   // the body stands in for a missing title
    if (n.title.empty()) return;                       // neither: nothing to show
    out.emplace_back(std::move(n));
}

// OSC 9 ; rest. ConEmu's numbered sub-commands (9;1 .. 9;12: 9;4 progress,
// 9;9 working directory) when `rest` starts with one; otherwise iTerm2's
// notification text -- as Ghostty and Windows Terminal tell them apart.
void handle_osc9(Model &m, std::string_view rest, Cmds &out) {
    std::size_t k = 0;
    int sub = 0;
    while (k < rest.size() && k < 3 && rest[k] >= '0' && rest[k] <= '9') sub = sub * 10 + (rest[k++] - '0');
    const bool conemu = k > 0 && sub >= 1 && sub <= 12 && (k == rest.size() || rest[k] == ';');
    if (!conemu) {
        Notify n;
        append_text(n.body, rest);
        emit_notify(std::move(n), out);
        return;
    }
    const std::string_view args = k < rest.size() ? rest.substr(k + 1) : std::string_view{};
    if (sub == 9) {
        // ConEmu's (and Windows Terminal's) working directory, a plain path,
        // often quoted -- what PowerShell and cmd prompts send on Windows,
        // where OSC 7 is rare.
        std::string_view p = args;
        if (p.size() >= 2 && p.front() == '"' && p.back() == '"') p = p.substr(1, p.size() - 2);
        if (!p.empty()) m.working_dir = std::string{p};
    } else if (sub == 4) {
        // 9 ; 4 ; state ; percent -- 0 none, 1 normal, 2 error, 3
        // indeterminate, 4 paused (a warning). Missing fields are 0.
        int st = 0, pc = 0;
        std::size_t i = 0;
        for (; i < args.size() && args[i] >= '0' && args[i] <= '9'; ++i) st = std::min(st * 10 + (args[i] - '0'), 99);
        if (i < args.size() && args[i] == ';')
            for (++i; i < args.size() && args[i] >= '0' && args[i] <= '9'; ++i) pc = std::min(pc * 10 + (args[i] - '0'), 999);
        if (st > 4) return;   // unknown: ignored
        Progress p;
        p.state = static_cast<Progress::State>(st);
        p.percent = static_cast<std::uint8_t>(std::min(pc, 100));
        if (p.state == Progress::State::none || p.state == Progress::State::indeterminate) p.percent = 0;
        if (p != m.progress) {
            m.progress = p;
            out.emplace_back(p);
        }
    }
    // (the rest -- sleep, message box, tab title, macros -- not here)
}

// OSC 99 ; metadata ; payload -- kitty's desktop notifications
// (sw.kovidgoyal.net/kitty/desktop-notifications). Chunks (d=0) gather by id
// until one says done; title/body may be base64 (e=1). Supported: p=title,
// body, close, ?; u (urgency), o (when), w (expiry). Unknown keys and
// payload types are ignored, as the spec asks.
void handle_osc99(Model &m, std::string_view rest, Cmds &out, bool bel) {
    const auto semi = rest.find(';');
    if (semi == std::string_view::npos) return;   // both semicolons are required
    const std::string_view meta = rest.substr(0, semi), payload = rest.substr(semi + 1);
    std::string id;
    std::string_view type = "title";
    bool done = true, b64 = false;
    int urgency = -1, expire = -2;
    std::optional<Notify::When> when;
    for (std::size_t a = 0; a <= meta.size();) {
        std::size_t b = meta.find(':', a);
        if (b == std::string_view::npos) b = meta.size();
        const std::string_view kv = meta.substr(a, b - a);
        a = b + 1;
        if (kv.size() < 2 || kv[1] != '=') continue;
        const std::string_view v = kv.substr(2);
        switch (kv[0]) {
        case 'i':
            id.clear();
            for (const char ch : v.substr(0, 128))
                if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_' || ch == '+' || ch == '.') id += ch;
            break;
        case 'd': done = v != "0"; break;
        case 'e': b64 = v == "1"; break;
        case 'p': type = v; break;
        case 'u': if (v == "0" || v == "1" || v == "2") urgency = v[0] - '0'; break;
        case 'o':
            if (v == "always") when = Notify::When::always;
            else if (v == "unfocused") when = Notify::When::unfocused;
            else if (v == "invisible") when = Notify::When::invisible;
            break;
        case 'w': {
            int w = 0;
            bool neg = false, ok = !v.empty();
            std::size_t i = 0;
            if (ok && v[0] == '-') { neg = true; i = 1; ok = v.size() > 1; }
            for (; ok && i < v.size(); ++i) {
                if (v[i] < '0' || v[i] > '9') ok = false;
                else w = std::min(w * 10 + (v[i] - '0'), 86'400'000);
            }
            if (ok) expire = neg ? -1 : w;
            break;
        }
        default: break;
        }
    }
    const std::string term = bel ? "\a" : "\x1b\\";
    const std::string rid = id.empty() ? "0" : id;
    if (type == "?") {   // what this terminal implements (the host shows them)
        out.emplace_back(WriteChild{"\x1b]99;i=" + rid + ":p=?;p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1" + term});
        return;
    }
    if (type == "close") {
        if (id.empty()) return;   // no id: a no-op
        m.notify_pending.erase(id);
        Notify n;
        n.id = id;
        n.close = true;
        out.emplace_back(std::move(n));
        return;
    }
    if (type != "title" && type != "body") return;   // icon, buttons, alive, ...: not here
    if (m.notify_pending.size() >= 16 && !m.notify_pending.contains(id)) m.notify_pending.clear();   // (abandoned chunks)
    Notify &n = m.notify_pending[id];
    n.id = id;
    if (urgency >= 0) n.urgency = static_cast<std::uint8_t>(urgency);
    if (when) n.when = *when;
    if (expire >= -1) n.expire_ms = expire;
    append_text(type == "title" ? n.title : n.body, b64 ? std::string_view{decode_base64(payload)} : payload);
    if (!done) return;
    Notify ready = std::move(n);
    m.notify_pending.erase(id);
    emit_notify(std::move(ready), out);
}

void handle_osc(Model &m, std::string_view d, Cmds &out, std::int64_t now_ms, bool bel) {
    if (d.size() >= 2 && (d.starts_with("0;") || d.starts_with("1;") || d.starts_with("2;"))) {
        // OSC 0: icon + window title; OSC 1: icon; OSC 2: window.
        std::string t = m.screen.title_from_osc(d.substr(2));
        if (d[0] != '2') m.screen.set_icon_title(t);
        if (d[0] != '1') {
            m.title = t;
            m.screen.set_window_title(t);
            out.emplace_back(SetTitle{std::move(t)});
        }
    } else if (d == "22" || d.starts_with("22;")) {
        // OSC 22: the mouse pointer's shape (kitty's spec; xterm's bare name)
        const std::string reply = m.screen.pointer_osc(d.size() > 3 ? d.substr(3) : std::string_view{}, m.cfg.pointer_known);
        if (!reply.empty()) out.emplace_back(WriteChild{"\x1b]22;" + reply + (bel ? "\a" : "\x1b\\")});
    } else if (d.starts_with("52;")) {
        // OSC 52 ; targets ; base64 | ?  (xterm ManipulateSelectionData).
        // Targets: s p q c 0-7, default "s0". A set is reported to the host
        // (SetClipboard) and remembered per target, so a query answers with
        // what the program itself stored. Hosts that want to expose the real
        // system clipboard can answer queries themselves instead
        // (Config::answer_clipboard_queries = false).
        const auto semi = d.find(';', 3);
        if (semi != std::string_view::npos) {
            std::string targets;
            for (char c : d.substr(3, semi - 3))
                if (std::string_view("spqc01234567").find(c) != std::string_view::npos &&
                    targets.find(c) == std::string::npos)
                    targets += c;
            if (targets.empty()) targets = "s0";
            const std::string_view b64 = d.substr(semi + 1);
            if (b64 == "?") {
                if (m.cfg.clipboard_host) {   // the host has the real clipboard: it answers, or refuses
                    ClipboardRead r;
                    r.targets = targets;
                    r.primary = targets.find('p') != std::string::npos && targets.find('c') == std::string::npos;
                    r.bel = bel;
                    out.emplace_back(std::move(r));
                } else if (m.cfg.answer_clipboard_queries) {
                    std::string value;
                    for (char t : targets)
                        if (auto it = m.selections.find(t); it != m.selections.end()) { value = encode_base64(it->second); break; }
                    out.emplace_back(WriteChild{"\x1b]52;" + targets + ';' + value + (bel ? "\a" : "\x1b\\")});
                }
            } else {
                // Decoded leniently (non-base64 bytes skipped, as xterm's
                // AppendToSelectionBuffer does); a query re-encodes.
                std::string text = decode_base64(b64);
                for (char t : targets) m.selections[t] = text;
                out.emplace_back(SetClipboard{std::move(text)});
            }
        }
    } else if (d.starts_with("5522;")) {
        // OSC 5522: kitty's clipboard, any MIME type (toe/term/clipboard.hpp)
        if (m.cfg.clipboard_host) clipboard_osc_5522(m, d.substr(5), out);
    } else if (handle_color_osc(m, d, out, bel)) {
        // OSC 4/5/10..19/104/105/110..119 (xterm colour control)
    } else if (d.starts_with("1337;File=") || d.starts_with("1337;MultipartFile=") || d.starts_with("1337;FilePart=") ||
               d == "1337;FileEnd") {
        // iTerm2 inline images (also WezTerm's, mintty's, Konsole's)
        (void)m.screen.inline_image(d.substr(5));
    } else if (d.starts_with("7;")) {
        // OSC 7: report the child's working directory (a file:// URI). The host
        // reads m.working_dir to spawn new tabs/splits in the same place; the
        // command log snapshots it per prompt for per-block cwd context.
        m.working_dir = std::string{d.substr(2)};
    } else if (d.starts_with("9;")) {
        // OSC 9: ConEmu's numbered sub-commands (progress, working
        // directory) or iTerm2's notification text
        handle_osc9(m, d.substr(2), out);
    } else if (d.starts_with("99;")) {
        handle_osc99(m, d.substr(3), out, bel);
    } else if (d.starts_with("777;notify;")) {
        // OSC 777 ; notify ; title ; body (urxvt's, foot's, Ghostty's)
        const std::string_view rest = d.substr(11);
        const auto semi = rest.find(';');
        Notify n;
        append_text(n.title, rest.substr(0, semi));
        if (semi != std::string_view::npos) append_text(n.body, rest.substr(semi + 1));
        emit_notify(std::move(n), out);
    } else if (d.starts_with("toe;cmdlog;")) {
        // toe's own: a host moved this terminal here, with its command marks
        // (restore.hpp). Other terminals ignore it.
        (void)apply_cmdlog(m, d.substr(11));
    } else if (d.starts_with("toe;picture;")) {
        // ...and a picture's placements, its pixels sent just before (restore.hpp)
        (void)apply_picture(m, d.substr(12));
    } else if (d.starts_with("toe;live;")) {
        // ...and the region its program redraws in place (pack.cpp): lines
        // relative to the cursor's
        std::vector<std::int64_t> v;
        for (std::string_view rest = d.substr(9); !rest.empty();) {
            const auto semi = rest.find(';');
            const std::string_view f = rest.substr(0, semi);
            std::int64_t x = 0;
            const auto [p, ec] = std::from_chars(f.data(), f.data() + f.size(), x);
            if (ec != std::errc{} || p != f.data() + f.size()) { v.clear(); break; }
            v.push_back(x);
            if (semi == std::string_view::npos) break;
            rest = rest.substr(semi + 1);
        }
        if (!m.screen.on_alt_screen() && (v.size() == 4 || v.size() == 7)) {
            const std::int64_t cur = cursor_line(m);
            Model::LiveRegion L;
            L.rising = v[0] != 0;
            L.last = {cur + v[1], cur + v[2], cur + v[3]};
            if (v.size() == 7) L.prev = {cur + v[4], cur + v[5], cur + v[6]};
            m.live = L;
        }
    } else if (d == "133;A" || d.starts_with("133;A;")) {
        // FTCS_PROMPT: a new prompt begins — open a fresh command block, tagged
        // with the cwd known so far.
        // A prompt drawn again, lower than before, with no command in between
        // (fish repainting on SIGWINCH while a resize raced it): the blank rows
        // left between the old start and the new one go, so gaps never pile up.
        if (!m.commands.blocks().empty()) {
            const auto &b = m.commands.blocks().back();
            const bool pending = b.output_row < 0 && !b.finished();
            const std::int64_t now = cursor_abs_row(m);
            if (pending && b.prompt_row >= 0 && b.prompt_row < now)
                (void)m.screen.collapse_blank_rows(b.prompt_row, now);
        }
        m.commands.mark_prompt(cursor_abs_row(m), m.working_dir);
        m.shell_zone = Model::ShellZone::prompt;
        m.live = {};   // a command boundary: no program's region spans it
    } else if (d == "133;B" || d.starts_with("133;B;")) {
        // FTCS_COMMAND_START: the typed command begins here (after the prompt).
        m.commands.mark_command(cursor_abs_row(m), m.screen.cursor().col.get());
        m.shell_zone = Model::ShellZone::command;
    } else if (d == "133;C" || d.starts_with("133;C;")) {
        // FTCS_COMMAND_EXECUTED: output starts (Enter pressed).
        // the typed line, while it still stands on the screen: what the
        // command draws next may cover it
        std::string line;
        if (!m.commands.blocks().empty()) {
            const auto &b = m.commands.blocks().back();
            if (b.input_row >= 0 && b.output_row < 0 && !b.finished()) {
                const std::int64_t now = cursor_abs_row(m);
                line = m.screen.text_between_abs(b.input_row, std::max(now, b.input_row + 1), b.input_col);
                while (!line.empty() && (line.back() == ' ' || line.back() == '\n' || line.back() == '\t')) line.pop_back();
                constexpr std::size_t kMaxLine = 2048;   // a pasted script is not a title
                if (line.size() > kMaxLine) {
                    std::size_t cut = kMaxLine;
                    while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;   // not inside a character
                    line.resize(cut);
                }
            }
        }
        m.commands.mark_output(cursor_abs_row(m), now_ms, std::move(line));
        m.shell_zone = Model::ShellZone::output;
        m.live = {};
    } else if (d == "133;D" || d.starts_with("133;D;")) {
        // FTCS_COMMAND_FINISHED: parse the optional exit code from 133;D;<code>.
        std::optional<int> code{};
        if (d.size() > 6) { // "133;D;" == 6 chars
            std::string_view cs = d.substr(6);
            const auto semi = cs.find(';'); // ignore any trailing ;params
            if (semi != std::string_view::npos) cs = cs.substr(0, semi);
            int v = 0;
            bool ok = !cs.empty();
            bool neg = false;
            std::size_t i = 0;
            if (ok && (cs[0] == '-' )) { neg = true; i = 1; }
            for (; i < cs.size() && ok; ++i) {
                if (cs[i] < '0' || cs[i] > '9') { ok = false; break; }
                push_digit(v, cs[i]);
            }
            if (ok) code = neg ? -v : v;
        }
        m.commands.mark_finished(cursor_abs_row(m), code, now_ms);
        m.shell_zone = Model::ShellZone::unknown;
    } else if (d.starts_with("8;")) {
        // OSC 8 hyperlink: 8 ; params ; URI. `params` may hold id=... An empty
        // URI (or the whole thing being just "8;;") closes the current link.
        const std::string_view rest = d.substr(2);
        const auto semi = rest.find(';');
        if (semi != std::string_view::npos) {
            m.screen.set_hyperlink(rest.substr(0, semi), rest.substr(semi + 1));
        } else {
            m.screen.set_hyperlink({}, {}); // malformed -> close
        }
    }
}

} // namespace

// Resolve a block's command / output text against the live Screen. Mirrors the
// split logic in Session::commands() (C often lands on the command's own row).
static std::pair<std::string, std::string> resolve_block_text(const Model &m,
                                                             const CommandBlock &b,
                                                             bool want_output) {
    const Screen &scr = m.screen;
    std::string command, output;
    if (!b.line.empty()) {
        command = b.line;
    } else if (b.input_row >= 0) {
        std::int64_t cmd_end = (b.output_row > b.input_row) ? b.output_row : b.input_row + 1;
        if (b.output_row < 0) cmd_end = scr.total_rows();
        if (cmd_end <= b.input_row) cmd_end = b.input_row + 1;
        command = scr.text_between_abs(b.input_row, cmd_end, b.input_col);
    }
    if (want_output && b.output_row >= 0) {
        std::int64_t out_start = b.output_row;
        if (b.input_row >= 0 && out_start <= b.input_row) out_start = b.input_row + 1;
        const std::int64_t out_end = (b.end_row >= 0) ? b.end_row : scr.total_rows();
        output = scr.text_between_abs(out_start, out_end);
    }
    return {std::move(command), std::move(output)};
}

// DEC 2034 Semantic Block Query CSI handling. Returns true if the sequence was a
// 2034 control/query (and was consumed), so the caller skips Screen::apply.
static bool handle_sbquery_csi(Model &m, const vt::CsiDispatch &c, Cmds &out) {
    auto has_param = [&](int v) {
        for (int p : c.params) if (p == v) return true;
        return false;
    };
    // CSI ? 2034 h / l  (enable / disable), and CSI ? 2034 $ p (DECRQM verify).
    if (c.private_marker && c.marker == '?' && has_param(2034)) {
        if (c.final == 'h') {
            out.emplace_back(WriteChild{m.sbquery.enable()});
            return true;
        }
        if (c.final == 'l') {
            m.sbquery.disable();
            return true;
        }
        if (c.final == 'p' && c.intermediates == "$") {
            out.emplace_back(WriteChild{m.sbquery.decrqm_reply()});
            return true;
        }
    }
    // CSI > Ps ; Pn ; T1;T2;T3;T4 b  — the query itself.
    if (c.marker == '>' && c.final == 'b') {
        std::string params;
        for (std::size_t i = 0; i < c.params.size(); ++i) {
            if (i) params += ';';
            params += std::to_string(c.params[i]);
        }
        BlockTextResolver res{[&m](const CommandBlock &b, bool wo) {
            return resolve_block_text(m, b, wo);
        }};
        out.emplace_back(WriteChild{m.sbquery.query(params, m.commands, res)});
        return true;
    }
    return false;
}


Cmds feed_output(Model &m, std::string_view bytes, std::int64_t now_ms) {
    Cmds out;
    // New output does NOT snap the view to the bottom: if the user has scrolled
    // up into history, they stay anchored to what they're reading (Screen's
    // scroll_up bumps the offset to keep it fixed). Only typing snaps to the
    // bottom (see the Key handler). At the live bottom (offset 0) output follows
    // the tail naturally, so both cases are already correct without a forced
    // scroll_to_bottom here — which was yanking readers down on every chunk.
    // The sink: the parser hands runs and C0 controls straight to the screen
    // (no Action variant, no visit); everything else arrives as an Action.
    struct Sink {
        Model &m;
        Cmds &out;
        std::int64_t now_ms;
        void print_run(std::string_view s) { const auto b = cursor_line(m); m.screen.apply_print_run(s, out); note_motion(m, b); }
        void print_text(std::span<const char32_t> t) { const auto b = cursor_line(m); m.screen.apply_print_text(t, out); note_motion(m, b); }
        void control(std::uint8_t b) { const auto at = cursor_line(m); m.screen.apply_control(b, out); note_motion(m, at); }
        void operator()(const vt::Action &a) {
            if (const auto *osc = std::get_if<vt::OscDispatch>(&a)) {
                handle_osc(m, osc->data, out, now_ms, osc->bel);
                m.screen.note_control();
            } else if (const auto *csi = std::get_if<vt::CsiDispatch>(&a);
                       csi && handle_sbquery_csi(m, *csi, out)) {
                // DEC 2034 control/query consumed — don't hand it to the Screen.
                m.screen.note_control();
            } else {
                const auto b = cursor_line(m);
                m.screen.apply(a, out); // Screen emits its own effects (replies, bell)
                note_motion(m, b);
                // a cleared screen (ED 2/3, RIS): nothing left to redraw in
                // place -- `clear` climbs home first, and what follows is text
                if (const auto *c = std::get_if<vt::CsiDispatch>(&a);
                    c && c->final == 'J' && !c->private_marker && c->intermediates.empty() && !c->params.empty() && (c->params[0] == 2 || c->params[0] == 3))
                    m.live = {};
                else if (const auto *e = std::get_if<vt::EscDispatch>(&a); e && e->final == 'c' && e->intermediates.empty())
                    m.live = {};
                // A size the program asked for takes effect before the next
                // byte, as in a real terminal: "resize; report size" in one
                // write must report the new size.
                if (auto req = m.screen.take_resize_request(); req && m.cfg.allow_resize_requests) {
                    resize(m, *req);
                    out.emplace_back(ResizePty{*req, true});
                }
            }
        }
    };
    m.parser.feed(std::span<const char>{bytes.data(), bytes.size()}, Sink{m, out, now_ms});

    // Refresh the command-minimap marks from the OSC-133 command log so the
    // renderer's scroll rail shows a live map of this session's commands
    // (success / failure / running), positioned in scrollback.
    {
        const auto &blocks = m.commands.blocks();
        std::vector<term::Screen::ScrollMark> marks;
        marks.reserve(blocks.size());
        for (const auto &b : blocks) {
            if (b.prompt_row < 0) continue;
            // Only mark blocks that actually ran a command: output started (C)
            // or finished (D). A bare prompt (or a prompt redraw) isn't a
            // command, so it gets no rail segment — matching the flyout list.
            if (b.output_row < 0 && !b.finished()) continue;
            const std::int64_t start = b.prompt_row;
            const std::int64_t end = (b.end_row >= 0) ? b.end_row + 1
                                     : (b.output_row >= 0) ? b.output_row + 1
                                                           : start + 1;
            using MS = term::Screen::MarkStatus;
            const MS st = !b.finished()      ? MS::running
                          : b.succeeded()     ? MS::ok
                                              : MS::failed;
            marks.push_back({start, end, st});
        }
        m.screen.set_scroll_marks(std::move(marks));
    }
    return out;
}

void resize(Model &m, Extent size) {
    auto &s = m.screen;
    if (size.cols <= 0 || size.rows <= 0) return;
    size = Screen::fit_size(size);   // what the grid will really be (two columns at least)
    if (size == s.size()) return;
    // Protect the prompt being edited: when shell integration says the cursor
    // is at a prompt (A/B seen, no C yet), its rows are cropped, not rewrapped
    // -- the shell erases and repaints them on SIGWINCH by row count.
    std::int64_t keep_from = -1;
    const auto z = m.commands.zone();
    if (m.cfg.protect_prompt_on_resize && !s.on_alt_screen() && (z == ShellZone::prompt || z == ShellZone::command) && !m.commands.blocks().empty()) {
        const auto &b = m.commands.blocks().back();
        const std::int64_t cur = s.viewport_to_abs(s.cursor().row.get()) + s.scroll_offset();
        if (b.prompt_row >= 0 && b.prompt_row <= cur && cur - b.prompt_row < s.size().rows) keep_from = b.prompt_row;
    }
    // Not at a prompt, an inline program redrawing a region in place: crop it,
    // its every row, down to the last (Config::crop_live_region_on_resize).
    bool to_end = false;
    const std::int64_t pushed0 = static_cast<std::int64_t>(s.pushed_rows());
    auto &L = m.live;
    if (const std::int64_t top = live_top(L); keep_from < 0 && m.cfg.crop_live_region_on_resize && !s.on_alt_screen() && top >= 0) {
        const std::int64_t top_row = top - pushed0;   // on the screen, at or above the cursor
        if (top_row >= 0 && top_row <= s.cursor().row.get()) {
            keep_from = static_cast<std::int64_t>(s.history_rows()) + top_row;
            to_end = true;
        }
    }
    // every line the runs name, through the rewrap (a line it dropped: none)
    const std::int64_t hist0 = static_cast<std::int64_t>(s.history_rows());
    s.resize(size, keep_from, to_end);
    // Command blocks store absolute rows: carry them through the rewrap.
    m.commands.remap([&](std::int64_t r) { return s.remap_abs_after_resize(r); });
    // ...and the live region's lines
    const std::int64_t hist1 = static_cast<std::int64_t>(s.history_rows()), pushed1 = static_cast<std::int64_t>(s.pushed_rows());
    const auto move = [&](std::int64_t &line) {
        if (line < 0) return true;
        const std::int64_t abs0 = hist0 + (line - pushed0);
        const std::int64_t at = abs0 >= 0 ? s.remap_abs_after_resize(abs0) : -1;
        if (at < 0) return false;
        line = pushed1 + (at - hist1);
        return true;
    };
    for (auto *r : {&L.last, &L.prev})
        if (!(move(r->top) && move(r->from) && move(r->low))) *r = {};
}

} // namespace toe::term
