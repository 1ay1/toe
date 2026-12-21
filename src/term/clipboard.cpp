// SPDX-License-Identifier: MIT
//
// OSC 5522, kitty's clipboard protocol, parsed; and the replies a host sends
// back (OSC 52 and 5522). See toe/term/clipboard.hpp.

#include "toe/term/clipboard.hpp"
#include "toe/term/update.hpp"

#include <optional>

namespace toe::term {

namespace {

constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int b64_value(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// Every byte in the alphabet or '=': what a packet of a split payload may hold.
bool b64_chars(std::string_view s) noexcept {
    for (char c : s)
        if (c != '=' && b64_value(c) < 0) return false;
    return true;
}

constexpr std::string_view kSt = "\x1b\\";

struct Meta {
    std::string type, status, loc, id;
    std::optional<std::string> mime, pw, name;   // decoded; nullopt: absent
    bool bad = false;                             // a base64 value that is not
};

// "type=read:mime=...:id=..." -- the keys this protocol has; others ignored.
Meta parse_meta(std::string_view s) {
    Meta m;
    while (!s.empty()) {
        const std::size_t colon = s.find(':');
        const std::string_view kv = s.substr(0, colon);
        s = colon == std::string_view::npos ? std::string_view{} : s.substr(colon + 1);
        const std::size_t eq = kv.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view k = kv.substr(0, eq), v = kv.substr(eq + 1);
        const auto decoded = [&](std::optional<std::string> &to) {
            std::string out;
            if (decode_base64_strict(v, out)) to = std::move(out);
            else m.bad = true;
        };
        if (k == "type") m.type = v;
        else if (k == "status") m.status = v;
        else if (k == "loc") m.loc = v;
        else if (k == "id") m.id = clipboard_id(v);
        else if (k == "mime") decoded(m.mime);
        else if (k == "pw") decoded(m.pw);
        else if (k == "name") decoded(m.name);
    }
    return m;
}

std::vector<std::string> words(std::string_view s) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r' || s[i] == '\f' || s[i] == '\v')) ++i;
        std::size_t j = i;
        while (j < s.size() && !(s[j] == ' ' || s[j] == '\t' || s[j] == '\n' || s[j] == '\r' || s[j] == '\f' || s[j] == '\v')) ++j;
        if (j > i) out.emplace_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

void abort_write(Model &m, Cmds &out, std::string_view why) {
    out.emplace_back(WriteChild{osc5522_status("write", why, m.clip_write.id)});
    m.clip_write = ClipboardWriting{};   // further packets wait for a new type=write
}

} // namespace

bool decode_base64_strict(std::string_view in, std::string &out) {
    if (in.size() % 4 != 0) return false;
    std::string r;
    r.reserve(in.size() / 4 * 3);
    for (std::size_t i = 0; i < in.size(); i += 4) {
        int v[4] = {0, 0, 0, 0};
        int pad = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = in[i + static_cast<std::size_t>(k)];
            if (c == '=') {
                if (i + 4 != in.size() || k < 2) return false;   // padding: only at the very end, at most two
                ++pad;
            } else {
                if (pad != 0) return false;                      // data after padding
                v[k] = b64_value(c);
                if (v[k] < 0) return false;
            }
        }
        const std::uint32_t n = (static_cast<std::uint32_t>(v[0]) << 18) | (static_cast<std::uint32_t>(v[1]) << 12) |
                                (static_cast<std::uint32_t>(v[2]) << 6) | static_cast<std::uint32_t>(v[3]);
        r += static_cast<char>((n >> 16) & 0xFF);
        if (pad < 2) r += static_cast<char>((n >> 8) & 0xFF);
        if (pad < 1) r += static_cast<char>(n & 0xFF);
    }
    out = std::move(r);
    return true;
}

std::string base64(std::string_view bytes) {
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 3 <= bytes.size(); i += 3) {
        const std::uint32_t n = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i])) << 16) |
                                (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8) |
                                static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i + 2]));
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += kAlphabet[(n >> 6) & 63];
        out += kAlphabet[n & 63];
    }
    if (const std::size_t rest = bytes.size() - i; rest > 0) {
        std::uint32_t n = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i])) << 16;
        if (rest == 2) n |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8;
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += rest == 2 ? kAlphabet[(n >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::string clipboard_id(std::string_view raw) {
    std::string out;
    for (char c : raw)
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '+' || c == '.')
            out += c;
    return out;
}

std::string osc52_reply(std::string_view targets, std::string_view bytes, bool bel) {
    std::string r = "\x1b]52;";
    r += targets.empty() ? std::string_view{"c"} : targets;
    r += ';';
    r += base64(bytes);
    r += bel ? std::string_view{"\a"} : kSt;
    return r;
}

std::string osc5522_status(std::string_view type, std::string_view status, std::string_view id) {
    std::string r = "\x1b]5522;type=";
    r += type;
    r += ":status=";
    r += status;
    if (!id.empty()) { r += ":id="; r += id; }
    r += kSt;
    return r;
}

std::string osc5522_read_reply(const std::vector<std::pair<std::string, std::string>> &items, std::string_view id) {
    constexpr std::size_t kChunk = 4096;   // the spec's most, before base64
    std::string r = osc5522_status("read", "OK", id);
    const std::string idpart = id.empty() ? std::string{} : ":id=" + std::string{id};
    for (const auto &[mime, data] : items) {
        const std::string head = "\x1b]5522;type=read:status=DATA:mime=" + base64(mime) + idpart + ';';
        std::size_t at = 0;
        do {   // an empty item still says it is there: one empty packet
            const std::string_view chunk = std::string_view{data}.substr(at, kChunk);
            r += head;
            r += base64(chunk);
            r += kSt;
            at += kChunk;
        } while (at < data.size());
    }
    r += osc5522_status("read", "DONE", id);
    return r;
}

std::string osc5522_list_reply(const std::vector<std::string> &mimes, std::string_view id, std::string_view pw, bool primary) {
    std::string extra;
    if (primary) extra += ":loc=primary";
    if (!pw.empty()) extra += ":pw=" + base64(pw);
    if (!id.empty()) extra += ":id=" + std::string{id};
    std::string list;
    for (const auto &mt : mimes) {
        if (!list.empty()) list += ' ';
        list += mt;
    }
    std::string r = "\x1b]5522;type=read:status=OK" + extra + std::string{kSt};
    r += "\x1b]5522;type=read:status=DATA:mime=Lg==" + extra + ';' + base64(list) + std::string{kSt};
    r += "\x1b]5522;type=read:status=DONE" + extra + std::string{kSt};
    return r;
}

void clipboard_osc_5522(Model &m, std::string_view d, Cmds &out) {
    const std::size_t semi = d.find(';');
    const Meta meta = parse_meta(d.substr(0, semi));
    const std::string_view payload = semi == std::string_view::npos ? std::string_view{} : d.substr(semi + 1);
    const bool primary = meta.loc == "primary";
    // a REPLY (it has a status) coming back -- a program echoing what the
    // terminal sent it -- is no request: answering it would loop
    if (!meta.status.empty()) return;
    if (meta.type == "read") {
        // a read the spec says to drop, not answer: a payload that is not base64
        std::string list;
        if (!decode_base64_strict(payload, list)) return;
        ClipboardRead r;
        r.kitty = true;
        r.mimes = words(list);
        r.primary = primary;
        r.id = meta.id;
        if (r.mimes.empty()) return;
        // a password counts only with its name (the spec); a bad one is none
        if (meta.pw && meta.name && !meta.bad) { r.pw = *meta.pw; r.name = *meta.name; }
        out.emplace_back(std::move(r));
    } else if (meta.type == "write") {
        m.clip_write = ClipboardWriting{};
        m.clip_write.open = true;
        m.clip_write.primary = primary;
        m.clip_write.id = meta.id;
        if (meta.pw && meta.name && !meta.bad) { m.clip_write.pw = *meta.pw; m.clip_write.name = *meta.name; }
    } else if (meta.type == "wdata") {
        if (!m.clip_write.open) return;   // after an error, or no write begun: ignored
        if (meta.bad || !b64_chars(payload)) return abort_write(m, out, "EINVAL");
        if (!meta.mime) {
            if (!payload.empty()) return abort_write(m, out, "EINVAL");   // data must say its type
            // the end: every type decoded whole, or none at all
            ClipboardWrite w;
            w.aliases = std::move(m.clip_write.aliases);
            w.primary = m.clip_write.primary;
            w.id = m.clip_write.id;
            w.pw = m.clip_write.pw;
            w.name = m.clip_write.name;
            for (auto &[mime, b64] : m.clip_write.items) {
                std::string bytes;
                if (!decode_base64_strict(b64, bytes)) return abort_write(m, out, "EINVAL");
                w.items.emplace_back(mime, std::move(bytes));
            }
            m.clip_write = ClipboardWriting{};
            out.emplace_back(std::move(w));
            return;
        }
        m.clip_write.bytes += payload.size();
        if (m.clip_write.bytes > kClipboardWriteMax) return abort_write(m, out, "EFBIG");
        auto &items = m.clip_write.items;
        if (items.empty() || items.back().first != *meta.mime) {
            for (auto &it : items)   // a type sent again later: its data goes on
                if (it.first == *meta.mime) { it.second += payload; return; }
            items.emplace_back(*meta.mime, std::string{payload});
        } else {
            items.back().second += payload;
        }
    } else if (meta.type == "walias") {
        if (!m.clip_write.open) return;
        std::string list;
        if (meta.bad || !meta.mime || !decode_base64_strict(payload, list)) return abort_write(m, out, "EINVAL");
        for (auto &a : words(list)) m.clip_write.aliases.emplace_back(std::move(a), *meta.mime);
    }
}

} // namespace toe::term
