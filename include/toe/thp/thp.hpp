// SPDX-License-Identifier: MIT
//
// toe::thp -- the Tab Hosting Protocol (docs/THP.md), as types.
//
// THP lets the program that KEEPS terminal programs alive (a host: a
// multiplexer, a server you ssh into) hand them to the terminal that SHOWS
// them, as the terminal's own tabs. It lives in toe because it is pure and
// shared: a host built on toe and a terminal built on toe speak it from the
// same header. Transports (sockets, pipes, ssh) are the host program's.
//
// Every message is a plain struct that names its fields ONCE:
//
//     struct Size {
//         static constexpr Type type = Type::size;
//         TabId tab{};                                   // -> the frame header
//         std::uint16_t cols = 0, rows = 0, px_w = 0, px_h = 0;
//         auto fields(this auto& s) { return std::tie(s.cols, s.rows, s.px_w, s.px_h); }
//     };
//
// and the codec is derived from that list: no per-message byte shuffling to
// get wrong, and the spec's rules hold by construction --
//
//   * a direction is a CLOSED set: `Up` (terminal -> host) and `Down`
//     (host -> terminal) are variants, so a host cannot even spell sending
//     `attach`, and a visitor that forgets a message does not compile;
//   * a tab-bound message carries `TabId tab` (a strong type, never a bare
//     u64), which rides in the header; anything else has tab 0;
//   * `Bytes` (the rest of the body) may only be the LAST field -- checked
//     at compile time;
//   * decoding is total: an unknown type is skipped (nullopt), a short body
//     reads its missing tail as defaults (§3 rules 1-3), trailing bytes are
//     ignored. Versions are additive, never a cliff.
//
// Pure: bytes in, values out. The in-band carrier (APC strings inside a
// tty) is inband.hpp.

#ifndef TOE_THP_THP_HPP
#define TOE_THP_THP_HPP

#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace toe::thp {

/// `hello.version`. 1: draft 2. 2: draft 3 -- a host that says 2 never resumes
/// a tab across a change of its size (§6, §8). A peer is never refused for
/// saying more (§4.4).
inline constexpr std::uint16_t kVersion = 2;
inline constexpr std::size_t kHeader = 4 + 1 + 8;           ///< len:u32 type:u8 tab:u64
inline constexpr std::uint32_t kMaxFrame = 64u << 20;       ///< what this side accepts (caps `max=`)
inline constexpr std::uint32_t kMaxList = 1u << 16;         ///< elements in any list of a message: more is damage
inline constexpr std::uint64_t kNothing = ~std::uint64_t{0}; ///< attach.have: "I hold nothing"

/// `error.code` (§5.4): what a program acts on. `error.text` is for a person.
/// A code a receiver does not know is `unsaid` to it.
namespace code {
inline constexpr std::uint32_t unsaid = 0;      ///< only the text says
inline constexpr std::uint32_t no_tab = 1;      ///< no such tab: it ended, or never was
inline constexpr std::uint32_t refused = 2;     ///< the frame is not one this side takes, or not now (§5.1)
inline constexpr std::uint32_t busy = 3;        ///< another terminal has the tab and keeps it: still listed, not shown here
inline constexpr std::uint32_t place = 4;       ///< a place could not be reached, or could not do it (§11)
inline constexpr std::uint32_t taken = 5;       ///< another terminal attached the tab this link showed: listed here now (§8)
inline constexpr std::uint32_t no_revive = 6;   ///< a restored tab's program could not be started again (§6.1)
inline constexpr std::uint32_t too_old = 7;     ///< this side needs a newer peer for what was asked (§4.4)
inline constexpr std::uint32_t inexact = 8;     ///< the snapshot that follows may not be the screen as it was: output was dropped (§6), or not read at its size (§8)
}  // namespace code

/// A tab's id: per host (per link, through a relay). Never a bare integer.
enum class TabId : std::uint64_t { none = 0 };
/// A channel (§13): the terminal picks even ids, the host odd ones.
enum class ChanId : std::uint32_t {};
/// A listener, named by the terminal that asked for it (0: "the terminal's own").
enum class ListenId : std::uint32_t {};

enum class Type : std::uint8_t {
    hello = 0x01, tabs = 0x02, open = 0x03, opened = 0x04, attach = 0x05, snapshot = 0x06,
    out = 0x07, in = 0x08, size = 0x09, sized = 0x0a, ack = 0x0b, checkpoint = 0x0c,
    detach = 0x0d, end = 0x0e, ended = 0x0f, meta = 0x10, layout = 0x11, claim = 0x12, handoff = 0x13,
    ping = 0x14, pong = 0x15, took = 0x16, mode = 0x17,
    listen = 0x20, listening = 0x21, connect = 0x22, connected = 0x23, data = 0x24, credit = 0x25,
    shut = 0x26, ports = 0x27,
    error = 0x7e, bye = 0x7f,
};

/// The rest of a body, unprefixed. Only ever a message's last field.
struct Bytes {
    std::string data;
    friend bool operator==(const Bytes&, const Bytes&) = default;
};

using Env = std::vector<std::pair<std::string, std::string>>;

// ── the records ─────────────────────────────────────────────────────────────

/// One row of `tabs`.
struct TabInfo {
    /// restored: the host restarted (a reboot) and kept the tab's screen, not
    /// its program; attaching it starts the program again, in its folder (§6.1)
    enum class State : std::uint8_t { free = 0, shown = 1, ended = 2, restored = 3 };
    std::uint64_t id = 0;
    std::string title, cwd, program;
    std::uint16_t cols = 0, rows = 0;
    State state = State::free;
    std::uint64_t at = 0;   ///< output produced so far
    std::string place;      ///< "": the host's own; else where a relay reaches it (§11), e.g. "dev"
    auto fields(this auto& s) { return std::tie(s.id, s.title, s.cwd, s.program, s.cols, s.rows, s.state, s.at, s.place); }
    friend bool operator==(const TabInfo&, const TabInfo&) = default;
};

// ── the messages (§5) ───────────────────────────────────────────────────────

struct Hello {
    static constexpr Type type = Type::hello;
    std::uint16_t version = kVersion;
    std::string who, place;
    std::vector<std::string> caps;
    auto fields(this auto& s) { return std::tie(s.version, s.who, s.place, s.caps); }
    /// caps "name=value" -> "value"; "name" -> ""; absent -> nullopt.
    [[nodiscard]] std::optional<std::string_view> cap(std::string_view name) const;
    friend bool operator==(const Hello&, const Hello&) = default;
};
struct Tabs {
    static constexpr Type type = Type::tabs;
    std::vector<TabInfo> list;
    auto fields(this auto& s) { return std::tie(s.list); }
    friend bool operator==(const Tabs&, const Tabs&) = default;
};
struct Open {
    static constexpr Type type = Type::open;
    static constexpr std::uint8_t kEphemeral = 1;   ///< end it when the link that opened it closes, unless claimed
    std::uint32_t req = 0;
    std::uint16_t cols = 80, rows = 24;
    std::string cwd;
    std::vector<std::string> argv;   ///< empty: the host's default shell
    Env env;                         ///< on top of the host's own
    std::uint8_t flags = 0;
    std::string place;               ///< "": here; else a place this relay reaches (caps `relay`, §11)
    auto fields(this auto& s) { return std::tie(s.req, s.cols, s.rows, s.cwd, s.argv, s.env, s.flags, s.place); }
    friend bool operator==(const Open&, const Open&) = default;
};
struct Opened {
    static constexpr Type type = Type::opened;
    TabId tab{};   ///< none: it failed, `error` says why
    std::uint32_t req = 0;
    std::string error;
    auto fields(this auto& s) { return std::tie(s.req, s.error); }
    friend bool operator==(const Opened&, const Opened&) = default;
};
struct Attach {
    static constexpr Type type = Type::attach;
    static constexpr std::uint8_t kHandoff = 1;   ///< same machine: hand me the pty itself (§2.3)
    TabId tab{};
    std::uint16_t cols = 0, rows = 0;
    std::uint64_t have = kNothing;        ///< the offset I already hold
    std::vector<std::string> formats;     ///< snapshot formats I read, best first
    std::uint8_t flags = 0;
    auto fields(this auto& s) { return std::tie(s.cols, s.rows, s.have, s.formats, s.flags); }
    friend bool operator==(const Attach&, const Attach&) = default;
};
struct Snapshot {
    static constexpr Type type = Type::snapshot;
    TabId tab{};
    std::uint64_t at = 0;
    std::string format;
    std::uint16_t cols = 0, rows = 0;
    Bytes data;
    auto fields(this auto& s) { return std::tie(s.at, s.format, s.cols, s.rows, s.data); }
    friend bool operator==(const Snapshot&, const Snapshot&) = default;
};
struct Out {
    static constexpr Type type = Type::out;
    TabId tab{};
    Bytes data;
    auto fields(this auto& s) { return std::tie(s.data); }
    friend bool operator==(const Out&, const Out&) = default;
};
struct In {
    static constexpr Type type = Type::in;
    TabId tab{};
    Bytes data;
    auto fields(this auto& s) { return std::tie(s.data); }
    friend bool operator==(const In&, const In&) = default;
};
struct Size {
    static constexpr Type type = Type::size;
    TabId tab{};
    std::uint16_t cols = 0, rows = 0, px_w = 0, px_h = 0;
    auto fields(this auto& s) { return std::tie(s.cols, s.rows, s.px_w, s.px_h); }
    friend bool operator==(const Size&, const Size&) = default;
};
/// §8.1: a size mark in a tab's stream -- the output after it was produced at
/// `cols` x `rows`. Sent only to a terminal that lists `sized`, which keeps its
/// screen for the tab at the marked size as it reads: no byte is ever read at
/// a size it was not drawn for, across a resume or its own resize. (Draft 2
/// used the type to tell several terminals whose size a shared tab had; no
/// host sent it, and its trailing `yours:u8` is gone.)
struct Sized {
    static constexpr Type type = Type::sized;
    TabId tab{};
    std::uint16_t cols = 0, rows = 0;
    auto fields(this auto& s) { return std::tie(s.cols, s.rows); }
    friend bool operator==(const Sized&, const Sized&) = default;
};
struct Ack {
    static constexpr Type type = Type::ack;
    TabId tab{};
    std::uint64_t upto = 0;
    auto fields(this auto& s) { return std::tie(s.upto); }
    friend bool operator==(const Ack&, const Ack&) = default;
};
struct Checkpoint {
    static constexpr Type type = Type::checkpoint;
    TabId tab{};
    std::uint64_t at = 0;
    std::string format;
    Bytes data;
    auto fields(this auto& s) { return std::tie(s.at, s.format, s.data); }
    friend bool operator==(const Checkpoint&, const Checkpoint&) = default;
};
struct Detach {
    static constexpr Type type = Type::detach;
    TabId tab{};
    auto fields(this auto&) { return std::tie(); }
    friend bool operator==(const Detach&, const Detach&) = default;
};
struct End {
    static constexpr Type type = Type::end;
    enum class How : std::uint8_t { hangup = 0, kill = 1 };
    TabId tab{};
    How how = How::hangup;
    auto fields(this auto& s) { return std::tie(s.how); }
    friend bool operator==(const End&, const End&) = default;
};
struct Ended {
    static constexpr Type type = Type::ended;
    TabId tab{};
    std::int32_t code = 0;
    auto fields(this auto& s) { return std::tie(s.code); }
    friend bool operator==(const Ended&, const Ended&) = default;
};
struct Meta {
    static constexpr Type type = Type::meta;
    TabId tab{};
    std::string title, cwd, program;
    auto fields(this auto& s) { return std::tie(s.title, s.cwd, s.program); }
    friend bool operator==(const Meta&, const Meta&) = default;
};
struct Layout {
    static constexpr Type type = Type::layout;
    std::string who;
    Bytes data;
    auto fields(this auto& s) { return std::tie(s.who, s.data); }
    friend bool operator==(const Layout&, const Layout&) = default;
};
struct Claim {
    static constexpr Type type = Type::claim;
    TabId tab{};
    auto fields(this auto&) { return std::tie(); }
    friend bool operator==(const Claim&, const Claim&) = default;
};
/// §2.3: the tab's pty and output ring, handed to a terminal on the same
/// machine. From here the terminal reads and writes the pty itself, and
/// appends what it reads to the ring; the host reads again after `detach`
/// (or the link's end). `handles` name OS objects the transport carries
/// (§2.3 lists them per `kind`); `from`..`at` is ring output the terminal
/// still has to show before what it reads itself.
struct Handoff {
    static constexpr Type type = Type::handoff;
    TabId tab{};
    std::string kind;                     ///< "posix" | "conpty"
    std::uint64_t from = 0, at = 0;       ///< show ring [from, at), then read the pty
    std::uint64_t ring = 0;               ///< the ring's capacity in bytes
    std::uint32_t pid = 0;                ///< the program's process
    std::vector<std::uint64_t> handles;
    auto fields(this auto& s) { return std::tie(s.kind, s.from, s.at, s.ring, s.pid, s.handles); }
    friend bool operator==(const Handoff&, const Handoff&) = default;
};
/// §7.1: is the other side there? Answered with `pong`, same id, at once.
/// Sent only to a peer that lists `ping` in caps.
struct Ping {
    static constexpr Type type = Type::ping;
    std::uint64_t id = 0;
    auto fields(this auto& s) { return std::tie(s.id); }
    friend bool operator==(const Ping&, const Ping&) = default;
};
struct Pong {
    static constexpr Type type = Type::pong;
    std::uint64_t id = 0;
    auto fields(this auto& s) { return std::tie(s.id); }
    friend bool operator==(const Pong&, const Pong&) = default;
};
/// §5.2: the input the host has taken for this tab, counted from the tab's
/// start. Sent on every attach before any `out`: a terminal that typed past
/// it before its link dropped knows exactly which keys never arrived.
struct Took {
    static constexpr Type type = Type::took;
    TabId tab{};
    std::uint64_t upto = 0;
    auto fields(this auto& s) { return std::tie(s.upto); }
    friend bool operator==(const Took&, const Took&) = default;
};
/// §5.3: how the tab's tty treats keys now (the host reads its pty's modes).
struct Mode {
    static constexpr Type type = Type::mode;
    static constexpr std::uint8_t kEcho = 1;     ///< the tty echoes what is typed
    static constexpr std::uint8_t kLines = 2;    ///< the tty edits a line before the program reads it (canonical)
    static constexpr std::uint8_t kSecret = 4;   ///< a line is read with echo off: a password, a passphrase
    TabId tab{};
    std::uint8_t flags = 0;
    auto fields(this auto& s) { return std::tie(s.flags); }
    friend bool operator==(const Mode&, const Mode&) = default;
};

// ── channels (§13): forwards, proxies, the agent ────────────────────────────────────────

struct Listen {
    static constexpr Type type = Type::listen;
    ListenId lid{};
    std::string bind;   ///< "tcp:127.0.0.1:9000" | "unix:/path" | "agent"
    auto fields(this auto& s) { return std::tie(s.lid, s.bind); }
    friend bool operator==(const Listen&, const Listen&) = default;
};
struct Listening {
    static constexpr Type type = Type::listening;
    ListenId lid{};
    std::string where, error;
    auto fields(this auto& s) { return std::tie(s.lid, s.where, s.error); }
    friend bool operator==(const Listening&, const Listening&) = default;
};
struct Connect {
    static constexpr Type type = Type::connect;
    ChanId chan{};
    ListenId lid{};       ///< H->T: the listener it arrived on; T->H: 0
    std::string target;   ///< T->H: what to reach on the host; H->T: ""
    auto fields(this auto& s) { return std::tie(s.chan, s.lid, s.target); }
    friend bool operator==(const Connect&, const Connect&) = default;
};
struct Connected {
    static constexpr Type type = Type::connected;
    ChanId chan{};
    std::string error;   ///< "": open
    auto fields(this auto& s) { return std::tie(s.chan, s.error); }
    friend bool operator==(const Connected&, const Connected&) = default;
};
struct Data {
    static constexpr Type type = Type::data;
    ChanId chan{};
    Bytes data;
    auto fields(this auto& s) { return std::tie(s.chan, s.data); }
    friend bool operator==(const Data&, const Data&) = default;
};
struct Credit {
    static constexpr Type type = Type::credit;
    ChanId chan{};
    std::uint32_t bytes = 0;
    auto fields(this auto& s) { return std::tie(s.chan, s.bytes); }
    friend bool operator==(const Credit&, const Credit&) = default;
};
struct Shut {
    static constexpr Type type = Type::shut;
    enum class How : std::uint8_t { writes = 0, both = 1 };
    ChanId chan{};
    How how = How::both;
    auto fields(this auto& s) { return std::tie(s.chan, s.how); }
    friend bool operator==(const Shut&, const Shut&) = default;
};
struct Port {
    enum class Proto : std::uint8_t { tcp = 0, udp = 1 };
    Proto proto = Proto::tcp;
    std::uint16_t port = 0;
    std::string program;
    auto fields(this auto& s) { return std::tie(s.proto, s.port, s.program); }
    friend bool operator==(const Port&, const Port&) = default;
};
struct Ports {
    static constexpr Type type = Type::ports;
    TabId tab{};
    std::vector<Port> list;
    auto fields(this auto& s) { return std::tie(s.list); }
    friend bool operator==(const Ports&, const Ports&) = default;
};

struct Error {
    static constexpr Type type = Type::error;
    TabId tab{};   ///< none: about the link
    std::uint32_t code = 0;
    std::string text;
    auto fields(this auto& s) { return std::tie(s.code, s.text); }
    friend bool operator==(const Error&, const Error&) = default;
};
struct Bye {
    static constexpr Type type = Type::bye;
    auto fields(this auto&) { return std::tie(); }
    friend bool operator==(const Bye&, const Bye&) = default;
};

/// Terminal -> host. Closed: a host handles exactly these.
using Up = std::variant<Hello, Open, Attach, In, Size, Ack, Checkpoint, Detach, End, Layout, Claim,   //
                        Listen, Connect, Connected, Data, Credit, Shut, Ping, Pong, Error, Bye>;
/// Host -> terminal. Closed: a terminal handles exactly these.
using Down = std::variant<Hello, Tabs, Opened, Snapshot, Out, Sized, Ended, Meta, Layout, Handoff,   //
                          Listening, Connect, Connected, Data, Credit, Shut, Ports, Took, Mode, Ping, Pong, Error, Bye>;

// ── concepts ────────────────────────────────────────────────────────────────

template <class T>
concept Record = requires(T& t, const T& c) { t.fields(); c.fields(); };

template <class M>
concept Message = Record<M> && requires { { M::type } -> std::convertible_to<Type>; };

/// Bound to one tab: its id rides in the frame header.
template <class M>
concept TabBound = Message<M> && requires(M m) { { m.tab } -> std::same_as<TabId&>; };

// ── the codec, derived from fields() ────────────────────────────────────────

namespace wire {

template <class T> struct is_vector : std::false_type {};
template <class T> struct is_vector<std::vector<T>> : std::true_type {};
template <class T> struct is_pair : std::false_type {};
template <class A, class B> struct is_pair<std::pair<A, B>> : std::true_type {};

template <class T>
concept Fixed = std::is_integral_v<T> || std::is_enum_v<T>;

/// The unsigned integer a Fixed field travels as.
template <class T> struct carrier { using type = std::make_unsigned_t<T>; };
template <class T> requires std::is_enum_v<T> struct carrier<T> { using type = std::make_unsigned_t<std::underlying_type_t<T>>; };
template <class T> using carrier_t = typename carrier<T>::type;

// declared first: each overload finds the others whatever order they nest in
template <Fixed T> void put(std::string& o, T v);
inline void put(std::string& o, const std::string& s);
inline void put(std::string& o, const Bytes& b);
template <class A, class B> void put(std::string& o, const std::pair<A, B>& p);
template <class T> void put(std::string& o, const std::vector<T>& v);
template <Record R> void put(std::string& o, const R& r);

template <Fixed T>
void put(std::string& o, T v) {
    using U = carrier_t<T>;
    const auto u = static_cast<U>(v);
    for (std::size_t i = 0; i < sizeof(U); ++i) o.push_back(static_cast<char>((static_cast<std::uint64_t>(u) >> (8 * i)) & 0xff));
}
inline void put(std::string& o, const std::string& s) {
    put(o, static_cast<std::uint32_t>(s.size()));
    o.append(s);
}
inline void put(std::string& o, const Bytes& b) { o.append(b.data); }
template <class A, class B>
void put(std::string& o, const std::pair<A, B>& p) {
    put(o, p.first);
    put(o, p.second);
}
template <class T>
void put(std::string& o, const std::vector<T>& v) {
    put(o, static_cast<std::uint32_t>(v.size()));
    for (const T& x : v) put(o, x);
}
/// A message's own fields, in order (the frame's length bounds them).
template <Record R>
void put_fields(std::string& o, const R& r) {
    std::apply([&](const auto&... f) { (put(o, f), ...); }, r.fields());
}
/// A record inside a body (a list's element, a field): `len:u32` and its
/// fields, so a record can grow as a message can -- a reader takes the
/// fields it knows and steps over the rest (§3, `rec`).
template <Record R>
void put(std::string& o, const R& r) {
    const std::size_t at = o.size();
    put(o, std::uint32_t{0});
    put_fields(o, r);
    const auto n = static_cast<std::uint32_t>(o.size() - at - 4);
    for (std::size_t i = 0; i < 4; ++i) o[at + i] = static_cast<char>((n >> (8 * i)) & 0xff);
}

/// Reads a body. Past the end every field reads as its zero value and
/// ok() turns false -- which a decoder accepts: missing tails are defaults.
class Reader {
  public:
    explicit Reader(std::string_view s) noexcept : s_(s) {}
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::size_t left() const noexcept { return s_.size() - at_; }

    template <Fixed T>
    void get(T& v) {
        using U = carrier_t<T>;
        if (left() < sizeof(U)) { fail(); v = T{}; return; }
        std::uint64_t u = 0;
        for (std::size_t i = 0; i < sizeof(U); ++i)
            u |= static_cast<std::uint64_t>(static_cast<unsigned char>(s_[at_ + i])) << (8 * i);
        at_ += sizeof(U);
        v = static_cast<T>(static_cast<U>(u));
    }
    void get(std::string& s) {
        std::uint32_t n = 0;
        get(n);
        if (!ok_ || left() < n) { fail(); s.clear(); return; }
        s.assign(s_.substr(at_, n));
        at_ += n;
    }
    void get(Bytes& b) {
        // (the frame's own string, when it may be had: a checkpoint or a
        // snapshot is megabytes, and a copy of it is that much new memory
        // on the thread that serves the link)
        if (owner_ != nullptr && left() >= kTake) {
            owner_->erase(0, at_);
            b.data = std::move(*owner_);
            owner_->clear();
            owner_ = nullptr;
            s_ = {};
            at_ = 0;
            return;
        }
        b.data.assign(s_.substr(at_));
        at_ = s_.size();
    }
    template <class A, class B>
    void get(std::pair<A, B>& p) {
        get(p.first);
        get(p.second);
    }
    template <class T>
    void get(std::vector<T>& v) {
        std::uint32_t n = 0;
        get(n);
        v.clear();
        // every element costs at least a byte: a count past what is left is
        // damage, not an allocation to make -- and the reservation is capped
        // too, or a frame of N one-byte elements would reserve N full-size
        // objects (a 64 MiB frame of empty strings: 2 GiB). The count itself
        // is capped as well: no list in THP is long (tabs, caps, an argv, an
        // environment), and a frame of millions of one-byte elements would
        // still build millions of objects one push at a time.
        if (!ok_ || n > left() || n > kMaxList) { if (n > left() || n > kMaxList) fail(); return; }
        v.reserve(std::min<std::size_t>(n, 1024));
        for (std::uint32_t i = 0; i < n && ok_; ++i) {
            T x{};
            get(x);
            if (ok_) v.push_back(std::move(x));
        }
    }
    /// A message's own fields (missing tail: defaults).
    template <Record R>
    void get_fields(R& r) {
        std::apply([&](auto&... f) { (get(f), ...); }, r.fields());
    }
    /// A record inside a body: its length, then its fields read within it
    /// -- a short (older) record reads its tail as defaults, a longer
    /// (newer) one's extra fields are stepped over.
    template <Record R>
    void get(R& r) {
        std::uint32_t n = 0;
        get(n);
        if (!ok_ || left() < n) { fail(); r = R{}; return; }
        Reader in{s_.substr(at_, n)};
        in.get_fields(r);
        at_ += n;
    }
    /// `body` is all this reads (from its first byte), and nobody needs it
    /// after: a `Bytes` field -- the rest of the body, the last field --
    /// takes the string itself.
    void may_take(std::string& body) noexcept {
        if (s_.data() == body.data() && s_.size() == body.size()) owner_ = &body;
    }

  private:
    static constexpr std::size_t kTake = 16u << 10;   ///< less than this is as soon copied
    void fail() noexcept { ok_ = false; at_ = s_.size(); }
    std::string_view s_;
    std::size_t at_ = 0;
    bool ok_ = true;
    std::string* owner_ = nullptr;
};

/// `Bytes` only as a message's last field (it takes the rest of the body).
template <class Tuple, std::size_t... I>
consteval bool bytes_last(std::index_sequence<I...>) {
    constexpr std::size_t n = sizeof...(I);
    return ((!std::is_same_v<std::remove_cvref_t<std::tuple_element_t<I, Tuple>>, Bytes> || I + 1 == n) && ...);
}
template <Record R>
consteval bool well_formed() {
    using Tuple = decltype(std::declval<R&>().fields());
    return bytes_last<Tuple>(std::make_index_sequence<std::tuple_size_v<Tuple>>{});
}

/// Each type at most once in a direction.
template <class... M>
consteval bool distinct_types() {
    constexpr std::array<Type, sizeof...(M)> ts{M::type...};
    for (std::size_t i = 0; i < ts.size(); ++i)
        for (std::size_t j = i + 1; j < ts.size(); ++j)
            if (ts[i] == ts[j]) return false;
    return true;
}
template <class V> struct set_ok;
template <class... M>
struct set_ok<std::variant<M...>> {
    static constexpr bool value = (Message<M> && ...) && (well_formed<M>() && ...) && distinct_types<M...>();
};

void header(std::string& o, Type t, std::uint64_t tab, std::size_t body);

}  // namespace wire

static_assert(wire::set_ok<Up>::value, "Up: every message well-formed, each type once");
static_assert(wire::set_ok<Down>::value, "Down: every message well-formed, each type once");

/// Append the message's frame to `out` (one pass: the body is written in
/// place and the length patched after; a queue appends without a copy).
template <Message M>
void encode_into(std::string& out, const M& m) {
    static_assert(wire::well_formed<M>(), "Bytes must be the last field");
    std::uint64_t tab = 0;
    if constexpr (TabBound<M>) tab = static_cast<std::uint64_t>(m.tab);
    const std::size_t at = out.size();
    wire::header(out, M::type, tab, 0);
    wire::put_fields(out, m);
    const auto len = static_cast<std::uint32_t>(out.size() - at - 4);
    for (std::size_t i = 0; i < 4; ++i) out[at + i] = static_cast<char>((len >> (8 * i)) & 0xff);
}

/// The message's frame, header and all.
template <Message M>
[[nodiscard]] std::string encode(const M& m) {
    std::string f;
    encode_into(f, m);
    return f;
}

/// One frame off the stream, not yet typed.
struct Frame {
    Type type{};
    std::uint64_t tab = 0;
    std::string body;
};

/// A frame typed into a direction's set. Unknown (or not in this
/// direction): nullopt -- skip it, as §3 rule 1 says.
template <class Set>
[[nodiscard]] std::optional<Set> decode(const Frame& f) {
    std::optional<Set> out;
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        (void)((std::variant_alternative_t<I, Set>::type == f.type
                    ? (out.emplace([&] {
                           using M = std::variant_alternative_t<I, Set>;
                           M m{};
                           wire::Reader r{f.body};
                           r.get_fields(m);
                           if constexpr (TabBound<M>) m.tab = static_cast<TabId>(f.tab);
                           return Set{std::in_place_index<I>, std::move(m)};
                       }()),
                       true)
                    : false) ||
               ...);
    }(std::make_index_sequence<std::variant_size_v<Set>>{});
    return out;
}
/// ...of a frame nobody needs after: its bytes go into the message (a
/// checkpoint, a snapshot, a part: megabytes) instead of a copy of them.
template <class Set>
[[nodiscard]] std::optional<Set> decode(Frame&& f) {
    std::optional<Set> out;
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        (void)((std::variant_alternative_t<I, Set>::type == f.type
                    ? (out.emplace([&] {
                           using M = std::variant_alternative_t<I, Set>;
                           M m{};
                           wire::Reader r{f.body};
                           r.may_take(f.body);
                           r.get_fields(m);
                           if constexpr (TabBound<M>) m.tab = static_cast<TabId>(f.tab);
                           return Set{std::in_place_index<I>, std::move(m)};
                       }()),
                       true)
                    : false) ||
               ...);
    }(std::make_index_sequence<std::variant_size_v<Set>>{});
    return out;
}

/// Splits a byte stream into frames, then types them for one direction.
template <class Set>
class Decoder {
  public:
    void feed(std::string_view bytes) { buf_.append(bytes); }
    /// The next message of this direction; unknown frames are skipped.
    std::optional<Set> next() {
        while (auto f = frame())
            if (auto m = decode<Set>(std::move(*f))) return m;
        return std::nullopt;
    }
    /// The next frame, untyped (a relay forwarding it, or a peer that must
    /// read an older layout itself); next() and raw() share the stream.
    std::optional<Frame> raw() { return frame(); }
    /// The stream is not THP (a length out of range): close the link.
    [[nodiscard]] bool bad() const noexcept { return bad_; }
    /// Bytes fed but not yet framed (a frame still arriving). A host that
    /// hands its links to another process -- an in-place upgrade -- passes
    /// these along and feed()s them to the new decoder: no byte is lost.
    [[nodiscard]] std::string_view pending() const noexcept { return std::string_view{buf_}.substr(head_); }

  private:
    std::optional<Frame> frame();
    std::string buf_;
    std::size_t head_ = 0;
    bool bad_ = false;
};

/// Shared by both directions' decoders.
std::optional<Frame> next_frame(std::string& buf, std::size_t& head, bool& bad);

template <class Set>
std::optional<Frame> Decoder<Set>::frame() {
    return next_frame(buf_, head_, bad_);
}

/// Visit with one lambda per message: `std::visit(overload{...}, msg)`.
template <class... F>
struct overload : F... {
    using F::operator()...;
};

}  // namespace toe::thp

#endif  // TOE_THP_THP_HPP
