// SPDX-License-Identifier: MIT
//
// toe::thp::inband -- THP inside a tty (include/toe/thp/inband.hpp).

#include "toe/thp/inband.hpp"

#include <array>
#include <charconv>

namespace toe::thp::inband {

namespace {

constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view kEsc = "\x1b_";
constexpr std::string_view kSt = "\x1b\\";

constexpr std::array<std::int8_t, 256> kValue = [] {
    std::array<std::int8_t, 256> v{};
    v.fill(-1);
    for (std::size_t i = 0; i < kAlphabet.size(); ++i) v[static_cast<unsigned char>(kAlphabet[i])] = static_cast<std::int8_t>(i);
    return v;
}();

std::optional<std::uint16_t> number(std::string_view s) {
    std::uint16_t v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

/// The key grammar: base64url, nothing that could end or split the string.
bool key_ok(std::string_view k) {
    if (k.empty() || k.size() > 128) return false;
    for (char c : k)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    return true;
}

std::string wrap_with(std::string_view frame, std::string_view key) {
    std::string out;
    out.reserve(frame.size() * 4 / 3 + 32);
    do {
        const std::string_view part = frame.substr(0, kPart);
        frame.remove_prefix(part.size());
        out += kEsc;
        out += frame.empty() ? "thp;" : "thp+";
        if (!key.empty()) {
            out += key;
            out += ';';
        }
        out += encode_base64(part);
        out += kSt;
    } while (!frame.empty());
    return out;
}

}  // namespace

std::string encode_base64(std::string_view in) {
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 3 <= in.size(); i += 3) {
        const std::uint32_t n = (static_cast<std::uint32_t>(static_cast<unsigned char>(in[i])) << 16) |
                                (static_cast<std::uint32_t>(static_cast<unsigned char>(in[i + 1])) << 8) |
                                static_cast<unsigned char>(in[i + 2]);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += kAlphabet[(n >> 6) & 63];
        out += kAlphabet[n & 63];
    }
    if (const std::size_t rest = in.size() - i; rest > 0) {
        std::uint32_t n = static_cast<std::uint32_t>(static_cast<unsigned char>(in[i])) << 16;
        if (rest == 2) n |= static_cast<std::uint32_t>(static_cast<unsigned char>(in[i + 1])) << 8;
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += rest == 2 ? kAlphabet[(n >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::optional<std::string> decode_base64(std::string_view in) {
    if (in.size() % 4 != 0) return std::nullopt;
    std::string out;
    out.reserve(in.size() / 4 * 3);
    for (std::size_t i = 0; i < in.size(); i += 4) {
        const bool final = i + 4 == in.size();
        const int pad = final ? (in[i + 3] == '=') + (in[i + 2] == '=') : 0;
        if (pad == 1 && in[i + 2] == '=') return std::nullopt;   // "x=y=" is not padding
        std::uint32_t n = 0;
        for (int k = 0; k < 4 - pad; ++k) {
            const std::int8_t v = kValue[static_cast<unsigned char>(in[i + static_cast<std::size_t>(k)])];
            if (v < 0) return std::nullopt;
            n |= static_cast<std::uint32_t>(v) << (18 - 6 * k);
        }
        out += static_cast<char>((n >> 16) & 0xff);
        if (pad < 2) out += static_cast<char>((n >> 8) & 0xff);
        if (pad < 1) out += static_cast<char>(n & 0xff);
        // canonical: the bits padding drops must be zero
        if ((pad == 2 && (n & 0xffff) != 0) || (pad == 1 && (n & 0xff) != 0)) return std::nullopt;
    }
    return out;
}

std::string wrap(std::string_view frame) { return wrap_with(frame, {}); }
std::string wrap(std::string_view frame, std::string_view key) { return wrap_with(frame, key); }

std::string query(std::uint16_t version) {
    return std::string{kEsc} + "thp?" + std::to_string(version) + std::string{kSt} + "\x1b[c";
}

std::string answer(std::string_view key, std::uint16_t version) {
    return std::string{kEsc} + "thp!" + std::to_string(version) + ";" + std::string{key} + std::string{kSt};
}

std::optional<Apc> parse(std::string_view d) {
    if (!d.starts_with("thp") || d.size() < 4) return std::nullopt;
    const char kind = d[3];
    d.remove_prefix(4);
    switch (kind) {
        case '?': {
            const auto v = number(d);
            if (!v) return std::nullopt;
            return Apc{Query{*v}};
        }
        case '!': {
            const auto semi = d.find(';');
            if (semi == std::string_view::npos) return std::nullopt;
            const auto v = number(d.substr(0, semi));
            const std::string_view key = d.substr(semi + 1);
            if (!v || !key_ok(key)) return std::nullopt;
            return Apc{Answer{*v, std::string{key}}};
        }
        case ';':
        case '+': {
            Part p;
            p.last = kind == ';';
            // base64 has no ';', so one before the payload is the key's end
            if (const auto semi = d.find(';'); semi != std::string_view::npos) {
                p.key.assign(d.substr(0, semi));
                if (!key_ok(p.key)) return std::nullopt;
                d.remove_prefix(semi + 1);
            }
            auto bytes = decode_base64(d);
            if (!bytes) return std::nullopt;
            p.bytes = std::move(*bytes);
            return Apc{std::move(p)};
        }
        default: return std::nullopt;
    }
}

// ── Scanner ─────────────────────────────────────────────────────────────────

void Scanner::feed(std::string_view bytes, std::vector<Piece>& out) {
    const auto text = [&](std::string_view s) { text_ += s; };
    const auto emit_text = [&] {
        if (text_.empty()) return;
        out.push_back(Piece{Piece::Kind::text, std::move(text_)});
        text_.clear();
    };
    std::size_t i = 0;
    while (i < bytes.size()) {
        // the common states take whole runs: everything up to the next ESC
        if (state_ == State::text) {
            const std::size_t e = bytes.find('\x1b', i);
            text(bytes.substr(i, e == std::string_view::npos ? std::string_view::npos : e - i));
            if (e == std::string_view::npos) break;
            state_ = State::esc;
            i = e + 1;
            continue;
        }
        if (state_ == State::apc) {
            const std::size_t e = bytes.find('\x1b', i);
            const std::size_t run = (e == std::string_view::npos ? bytes.size() : e) - i;
            if (apc_.size() + run > kMaxApc) {   // no THP string is this long: not ours, give it back
                const std::size_t fits = kMaxApc - apc_.size();
                apc_.append(bytes.substr(i, fits));
                text(kEsc);
                text(apc_);
                apc_.clear();
                state_ = State::text;
                i += fits;
                continue;
            }
            apc_.append(bytes.substr(i, run));
            if (e == std::string_view::npos) break;
            state_ = State::apc_esc;
            i = e + 1;
            continue;
        }
        const char c = bytes[i++];
        switch (state_) {
            case State::text:
            case State::apc: break;   // taken above
            case State::esc:
                if (c == '_') {
                    state_ = State::apc;
                    apc_.clear();
                } else if (c == '\x1b') {
                    text_ += c;   // the first ESC was its own; this one may start something
                } else {
                    text_ += '\x1b';
                    text_ += c;
                    state_ = State::text;
                }
                break;
            case State::apc_esc:
                if (c == '\\') {
                    if (apc_.starts_with("thp")) {
                        emit_text();
                        out.push_back(Piece{Piece::Kind::apc, std::move(apc_)});
                    } else {   // someone else's APC: passed on whole
                        text(kEsc);
                        text(apc_);
                        text(kSt);
                    }
                    apc_.clear();
                    state_ = State::text;
                } else {
                    // ESC inside the string cancels it (ECMA-48): what was
                    // gathered is plain bytes, and this ESC starts afresh
                    text(kEsc);
                    text(apc_);
                    apc_.clear();
                    state_ = State::esc;
                    // re-run c in the esc state
                    if (c == '_') {
                        state_ = State::apc;
                    } else if (c == '\x1b') {
                        text_ += '\x1b';
                    } else {
                        text_ += '\x1b';
                        text_ += c;
                        state_ = State::text;
                    }
                }
                break;
        }
    }
    emit_text();
}

void Scanner::flush(std::vector<Piece>& out) {
    switch (state_) {
        case State::text: break;
        case State::esc: text_ += '\x1b'; break;
        case State::apc:
            text_ += kEsc;
            text_ += apc_;
            break;
        case State::apc_esc:
            text_ += kEsc;
            text_ += apc_;
            text_ += '\x1b';
            break;
    }
    apc_.clear();
    state_ = State::text;
    if (!text_.empty()) {
        out.push_back(Piece{Piece::Kind::text, std::move(text_)});
        text_.clear();
    }
}

}  // namespace toe::thp::inband
