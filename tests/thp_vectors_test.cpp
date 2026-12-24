// SPDX-License-Identifier: MIT
//
// thp_vectors_test -- docs/thp-vectors.json is what this codec writes.
//
// The vectors are for a THP codec in ANY language: each frame as the values
// it carries and the bytes it is, the evolution rules (§3) as bytes a decoder
// must take and what it must read them as, and the tty carrier (§2.2, §4.2)
// as the exact strings. They are generated here, from the reference codec, and
// checked in; this test fails when the file and the codec part ways, so
// neither can change without the other.
//
//     thp_vectors_test <path>            compare (the test)
//     thp_vectors_test <path> --write    write the file again

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "toe/thp/inband.hpp"
#include "toe/thp/thp.hpp"

namespace {

using namespace toe::thp;
namespace ib = toe::thp::inband;

std::string hex(std::string_view bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s;
    s.reserve(bytes.size() * 2);
    for (const char c : bytes) {
        const auto u = static_cast<unsigned char>(c);
        s.push_back(kDigits[u >> 4]);
        s.push_back(kDigits[u & 15]);
    }
    return s;
}

/// A JSON string: ASCII as it is, everything else (ESC, a base64 `+`) spelled out.
std::string quoted(std::string_view s) {
    std::string o = "\"";
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            o.push_back('\\');
            o.push_back(c);
        } else if (u < 0x20 || u >= 0x7f) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(u));
            o += b;
        } else {
            o.push_back(c);
        }
    }
    return o + "\"";
}

// ── a message's fields as JSON, in wire order ───────────────────────────────
// (the same walk the codec does: fields() names them once)

template <wire::Fixed T> void put(std::string& o, T v);
void put(std::string& o, const std::string& s);
void put(std::string& o, const Bytes& b);
template <class A, class B> void put(std::string& o, const std::pair<A, B>& p);
template <class T> void put(std::string& o, const std::vector<T>& v);
template <Record R> void put(std::string& o, const R& r);

template <wire::Fixed T>
void put(std::string& o, T v) {
    if constexpr (std::is_enum_v<T>) o += std::to_string(static_cast<std::underlying_type_t<T>>(v));
    else o += std::to_string(v);
}
void put(std::string& o, const std::string& s) { o += quoted(s); }
void put(std::string& o, const Bytes& b) { o += "{\"bytes\": \"" + hex(b.data) + "\"}"; }
template <class A, class B>
void put(std::string& o, const std::pair<A, B>& p) {
    o += "[";
    put(o, p.first);
    o += ", ";
    put(o, p.second);
    o += "]";
}
template <class T>
void put(std::string& o, const std::vector<T>& v) {
    o += "[";
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i > 0) o += ", ";
        put(o, v[i]);
    }
    o += "]";
}
template <Record R>
void put(std::string& o, const R& r) {
    o += "[";
    bool first = true;
    std::apply([&](const auto&... f) { ((o += std::exchange(first, false) ? "" : ", ", put(o, f)), ...); }, r.fields());
    o += "]";
}

const char* name_of(Type t) {
    switch (t) {
        case Type::hello: return "hello";
        case Type::tabs: return "tabs";
        case Type::open: return "open";
        case Type::opened: return "opened";
        case Type::attach: return "attach";
        case Type::snapshot: return "snapshot";
        case Type::out: return "out";
        case Type::in: return "in";
        case Type::size: return "size";
        case Type::sized: return "sized";
        case Type::ack: return "ack";
        case Type::checkpoint: return "checkpoint";
        case Type::detach: return "detach";
        case Type::end: return "end";
        case Type::ended: return "ended";
        case Type::meta: return "meta";
        case Type::layout: return "layout";
        case Type::claim: return "claim";
        case Type::handoff: return "handoff";
        case Type::ping: return "ping";
        case Type::pong: return "pong";
        case Type::took: return "took";
        case Type::mode: return "mode";
        case Type::listen: return "listen";
        case Type::listening: return "listening";
        case Type::connect: return "connect";
        case Type::connected: return "connected";
        case Type::data: return "data";
        case Type::credit: return "credit";
        case Type::shut: return "shut";
        case Type::ports: return "ports";
        case Type::error: return "error";
        case Type::bye: return "bye";
    }
    return "?";
}

/// `"name": ..., "type": ..., "tab": ..., "fields": [...]` of one message.
template <Message M>
std::string said(const M& m) {
    std::uint64_t tab = 0;
    if constexpr (TabBound<M>) tab = static_cast<std::uint64_t>(m.tab);
    std::string o = std::string{"\"name\": \""} + name_of(M::type) + "\", \"type\": " + std::to_string(static_cast<int>(M::type)) +
                    ", \"tab\": " + std::to_string(tab) + ", \"fields\": ";
    put(o, m);
    return o;
}

std::string doc;

template <Message M>
void frame(const char* dir, const M& m, bool last = false) {
    doc += "    {\"dir\": \"" + std::string{dir} + "\", " + said(m) + ",\n     \"hex\": \"" + hex(encode(m)) + "\"}" + (last ? "\n" : ",\n");
}

/// Bytes a decoder is given, and what it must make of them: one message, nothing (skipped), or damage.
template <class Set>
void reads(const char* rule, const char* what, std::string_view bytes, bool last = false) {
    Decoder<Set> d;
    d.feed(bytes);
    std::string as = "null";
    if (auto m = d.next()) as = "{" + std::visit([](const auto& x) { return said(x); }, *m) + "}";
    else if (d.bad()) as = "\"damage\"";
    doc += "    {\"rule\": " + quoted(rule) + ", \"what\": " + quoted(what) + ",\n     \"hex\": \"" + hex(bytes) + "\",\n     \"reads_as\": " + as + "}" +
           (last ? "\n" : ",\n");
}

void carried(const char* what, const std::string& text, std::string_view frame_bytes = {}, bool last = false) {
    doc += "    {\"what\": " + quoted(what) + ",\n     \"text\": " + quoted(text) +
           (frame_bytes.empty() ? std::string{} : ",\n     \"frame\": \"" + hex(frame_bytes) + "\"") + "}" + (last ? "\n" : ",\n");
}

void build() {
    const TabId t{7};
    doc = "{\n"
          "  \"protocol\": \"THP\",\n"
          "  \"version\": " + std::to_string(kVersion) + ",\n"
          "  \"spec\": \"docs/THP.md\",\n"
          "  \"how\": [\n"
          "    \"frames: encode `fields` (in wire order, §5) as message `name` for tab `tab`; the bytes must be `hex`. Decode `hex`; the values must be `fields`.\",\n"
          "    \"a field is a number (u8 u16 u32 u64 i32), a string (str), a list, a two-element list (pair), a list of a record's fields (rec), or {bytes: hex} (bytes, the rest of the body).\",\n"
          "    \"decoding: feed `hex` to a decoder; it must yield `reads_as`: one message, null (the frame is skipped) or damage (close the link).\",\n"
          "    \"inband: `text` is the exact string on the tty (ESC is \\\\u001b); where `frame` is given, the string carries that frame.\"\n"
          "  ],\n"
          "  \"frames\": [\n";
    // the spec's own vector (Appendix B), then every message, both directions
    frame("both", Hello{.version = 1, .who = "a", .place = "b", .caps = {}});
    frame("both", Hello{.who = "example 1.0", .place = "dev", .caps = {"window=1048576", "snap=vt", "checkpoint", "ping", "instance=k3J9"}});
    frame("down", Tabs{.list = {TabInfo{.id = 7, .title = "vim", .cwd = "/src", .program = "vim", .cols = 120, .rows = 40, .state = TabInfo::State::shown, .at = 48213},
                                TabInfo{.id = 9, .title = "logs", .cwd = "/var/log", .program = "tail", .cols = 80, .rows = 24, .state = TabInfo::State::restored, .at = 0, .place = "pi"}}});
    frame("up", Open{.req = 3, .cols = 120, .rows = 40, .cwd = "/src", .argv = {"vim", "a b"}, .env = {{"TERM", "xterm-256color"}}, .flags = Open::kEphemeral, .place = "dev"});
    frame("down", Opened{.tab = t, .req = 3});
    frame("down", Opened{.req = 4, .error = "no such program"});
    frame("up", Attach{.tab = t, .cols = 120, .rows = 40, .formats = {"vt"}});
    frame("up", Attach{.tab = t, .cols = 120, .rows = 40, .have = 48213, .formats = {"x-toe-pack-1", "vt"}, .flags = Attach::kHandoff});
    frame("down", Snapshot{.tab = t, .at = 48213, .format = "vt", .cols = 120, .rows = 40, .data = {"\x1b[2J\x1b[Hhi"}});
    frame("down", Out{.tab = t, .data = {"hello\r\n"}});
    frame("up", In{.tab = t, .data = {"ls\r"}});
    frame("up", Size{.tab = t, .cols = 132, .rows = 43, .px_w = 1320, .px_h = 860});
    frame("down", Sized{.tab = t, .cols = 132, .rows = 43});
    frame("up", Ack{.tab = t, .upto = 1048576});
    frame("up", Checkpoint{.tab = t, .at = 48213, .format = "vt", .data = {"\x1b[2J"}});
    frame("up", Detach{.tab = t});
    frame("up", End{.tab = t, .how = End::How::kill});
    frame("down", Ended{.tab = t, .code = -1});
    frame("down", Ended{.tab = t, .code = 137});
    frame("down", Meta{.tab = t, .title = "vim", .cwd = "/src", .program = "vim"});
    frame("both", Layout{.who = "example", .data = {"{\"tabs\":[7,9]}"}});
    frame("up", Claim{.tab = t});
    frame("down", Handoff{.tab = t, .kind = "posix", .from = 48000, .at = 48213, .ring = 4194304, .pid = 4242, .handles = {0, 1}});
    frame("both", Ping{.id = 0x1122334455667788ull});
    frame("both", Pong{.id = 0x1122334455667788ull});
    frame("down", Took{.tab = t, .upto = 3});
    frame("down", Mode{.tab = t, .flags = Mode::kLines | Mode::kSecret});
    frame("up", Listen{.lid = ListenId{2}, .bind = "tcp:127.0.0.1:9000"});
    frame("down", Listening{.lid = ListenId{2}, .where = "127.0.0.1:9000"});
    frame("both", Connect{.chan = ChanId{4}, .lid = ListenId{0}, .target = "tcp:localhost:3000"});
    frame("both", Connected{.chan = ChanId{4}});
    frame("both", Data{.chan = ChanId{4}, .data = {"GET / HTTP/1.1\r\n"}});
    frame("both", Credit{.chan = ChanId{4}, .bytes = 262144});
    frame("both", Shut{.chan = ChanId{4}, .how = Shut::How::writes});
    frame("down", Ports{.tab = t, .list = {Port{.proto = Port::Proto::tcp, .port = 3000, .program = "node"}}});
    frame("both", Error{.tab = t, .code = code::taken, .text = "taken by another window"});
    frame("both", Error{.code = code::too_old, .text = "needs version 2"});
    frame("both", Bye{}, true);
    doc += "  ],\n"
           "  \"decoding\": [\n";
    {
        // §3 rule 1: a type nobody knows, between two frames that are known
        std::string unknown;
        wire::header(unknown, static_cast<Type>(0x7d), 5, 3);
        unknown += "xyz";
        reads<Down>("3.1", "a frame of a type the receiver does not know is skipped: the frame after it is read", unknown + encode(Out{.tab = t, .data = {"x"}}));
        // rule 2: an older peer's shorter body
        std::string older;
        wire::header(older, Type::attach, 7, 4);
        wire::put(older, std::uint16_t{80});
        wire::put(older, std::uint16_t{24});
        reads<Up>("3.2", "a body that ends early reads its missing tail as zero values: 0, \"\", an empty list (attach with only cols and rows)", older);
        // rule 3: a newer peer's longer body
        std::string newer = encode(Size{.tab = t, .cols = 100, .rows = 30});
        newer[0] = static_cast<char>(newer[0] + 3);
        newer += "\x01\x02\x03";
        reads<Up>("3.3", "trailing bytes the receiver does not understand are ignored (size with three more bytes)", newer);
        // rec: a record that grew
        std::string body;
        wire::put(body, std::uint32_t{1});
        std::string rec;
        wire::put_fields(rec, TabInfo{.id = 7, .title = "vim", .cols = 80, .rows = 24});
        rec += "\xaa\xbb";   // a field a newer host appended
        wire::put(body, static_cast<std::uint32_t>(rec.size()));
        body += rec;
        std::string grown;
        wire::header(grown, Type::tabs, 0, body.size());
        grown += body;
        reads<Down>("3 rec", "a record carries its length, so it may gain fields too: the two extra bytes inside this TabInfo are stepped over", grown);
        // a list that claims more than the body holds
        std::string liar;
        wire::header(liar, Type::tabs, 0, 4);
        wire::put(liar, std::uint32_t{0xffffffffu});
        reads<Down>("3 list", "a list count past what the body can hold is damage to that list, not an allocation: it reads empty", liar);
        // a length below the header's own 9
        reads<Down>("3 len", "len below 9 cannot be a frame: the stream is not THP, close the link", std::string_view{"\x03\x00\x00\x00\x07\x00\x00\x00\x00\x00\x00\x00\x00", 13});
        // half a frame
        const std::string whole = encode(Out{.tab = t, .data = {"hello"}});
        reads<Down>("3 split", "half a frame is no frame yet: wait for the rest (this is the first 10 bytes of an 18-byte frame)", std::string_view{whole}.substr(0, 10), true);
    }
    doc += "  ],\n"
           "  \"inband\": [\n";
    {
        const std::string key = "k3J9xQa0k3J9xQa0k3J9xQ";
        carried("the host's question, with DA1 behind it (4.2)", ib::query());
        carried("the terminal's answer, before its answer to DA1", ib::answer(key));
        const std::string hello = encode(Hello{.who = "example 1.0", .place = "dev", .caps = {"ping"}});
        carried("host to terminal: one frame in one APC string (2.2)", ib::wrap(hello), hello);
        const std::string in = encode(In{.tab = t, .data = {"ls\r"}});
        carried("terminal to host: the same, with the key", ib::wrap(in, key), in);
        const std::string big = encode(Out{.tab = t, .data = {std::string(ib::kPart, 'x')}});
        carried("a frame longer than 3072 bytes is split: `thp+` for every part but the last, `thp;` for the last", ib::wrap(big), big, true);
    }
    doc += "  ]\n"
           "}\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fputs("usage: thp_vectors_test <docs/thp-vectors.json> [--write]\n", stderr);
        return 2;
    }
    build();
    if (argc > 2 && std::string_view{argv[2]} == "--write") {
        std::ofstream f(argv[1], std::ios::binary | std::ios::trunc);
        f << doc;
        std::printf("wrote %s (%zu bytes)\n", argv[1], doc.size());
        return f ? 0 : 1;
    }
    std::ifstream f(argv[1], std::ios::binary);
    const std::string have{std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{}};
    if (have == doc) {
        std::puts("  ok    docs/thp-vectors.json is what the codec writes");
        return 0;
    }
    std::size_t at = 0;
    while (at < have.size() && at < doc.size() && have[at] == doc[at]) ++at;
    std::printf("  FAIL  docs/thp-vectors.json and the codec part ways at byte %zu (run: thp_vectors_test %s --write, and read the diff)\n", at, argv[1]);
    return 1;
}
