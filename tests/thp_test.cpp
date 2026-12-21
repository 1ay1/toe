// SPDX-License-Identifier: MIT
//
// thp_test -- THP (docs/THP.md): the codec keeps the spec.
//
// Every message of both directions round-trips; the spec's test vector is
// byte-exact; and the evolution rules hold -- an unknown frame is skipped, a
// short (older) body reads its missing tail as defaults, trailing bytes are
// ignored, a garbage length poisons the stream instead of allocating. Then
// the in-band carrier: base64 is canonical, keys are checked, and the stdin
// scanner finds THP strings and passes everything else through, byte for
// byte, however the stream is chunked.

#include <cstdio>
#include <string>
#include <variant>

#include "toe/thp/inband.hpp"
#include "toe/thp/thp.hpp"

namespace {

int failures = 0;

struct Check {
    void operator()(bool passed, const char* what) {
        std::printf("  %s  %s\n", passed ? "ok  " : "FAIL", what);
        failures += passed ? 0 : 1;
    }
};

using namespace toe::thp;

/// encode -> split across two feeds -> decode: the same value back.
template <class Set, class M>
bool round_trips(const M& m) {
    const std::string wire = encode(m);
    Decoder<Set> d;
    d.feed(std::string_view{wire}.substr(0, wire.size() / 2));
    if (d.next()) return false;   // half a frame is no frame
    d.feed(std::string_view{wire}.substr(wire.size() / 2));
    const auto got = d.next();
    return got && std::holds_alternative<M>(*got) && std::get<M>(*got) == m && !d.next();
}

}  // namespace

int main() {
    Check ok;
    // ── the spec's test vector (Appendix B) ───────────────────────────────
    {
        const std::string w = encode(Hello{.version = 1, .who = "a", .place = "b", .caps = {}});
        const unsigned char want[] = {0x19, 0, 0, 0, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0,
                                      1, 0, 0, 0, 'a', 1, 0, 0, 0, 'b', 0, 0, 0, 0};
        ok(w == std::string(reinterpret_cast<const char*>(want), sizeof want), "thp: hello encodes as the spec's test vector");
    }

    // ── every message, both directions ────────────────────────────────────
    const TabId t{7};
    bool up = round_trips<Up>(Hello{.who = "hand 0.5", .place = "dev", .caps = {"checkpoint", "window=1048576"}}) &&
              round_trips<Up>(Open{.req = 3, .cols = 120, .rows = 40, .cwd = "/src", .argv = {"vim", "x"},
                                   .env = {{"A", "1"}}, .flags = Open::kEphemeral}) &&
              round_trips<Up>(Attach{.tab = t, .cols = 80, .rows = 24, .have = 4096, .formats = {"x-toe-pack-1", "vt"}}) &&
              round_trips<Up>(Attach{.tab = t, .have = 0, .flags = Attach::kHandoff}) &&
              round_trips<Up>(In{.tab = t, .data = {std::string("ls\r\0\xff", 5)}}) &&
              round_trips<Up>(Size{.tab = t, .cols = 1, .rows = 2, .px_w = 3, .px_h = 4}) &&
              round_trips<Up>(Ack{.tab = t, .upto = 1ull << 40}) &&
              round_trips<Up>(Checkpoint{.tab = t, .at = 99, .format = "vt", .data = {"\x1b[H"}}) &&
              round_trips<Up>(Detach{.tab = t}) && round_trips<Up>(End{.tab = t, .how = End::How::kill}) &&
              round_trips<Up>(Layout{.who = "hand", .data = {"blob"}}) && round_trips<Up>(Claim{.tab = t}) &&
              round_trips<Up>(Error{.tab = t, .code = 2, .text = "no"}) && round_trips<Up>(Bye{}) &&
              round_trips<Up>(Listen{.lid = ListenId{4}, .bind = "agent"}) &&
              round_trips<Up>(Connect{.chan = ChanId{2}, .target = "tcp:localhost:3000"}) &&
              round_trips<Up>(Connected{.chan = ChanId{3}}) &&
              round_trips<Up>(Data{.chan = ChanId{2}, .data = {std::string("\0\1\2", 3)}}) &&
              round_trips<Up>(Credit{.chan = ChanId{2}, .bytes = 65536}) &&
              round_trips<Up>(Shut{.chan = ChanId{2}, .how = Shut::How::writes});
    ok(up, "thp: every terminal->host message round-trips");
    bool down = round_trips<Down>(Tabs{.list = {TabInfo{.id = 7, .title = "vim", .cwd = "/", .program = "vim", .cols = 80,
                                                        .rows = 24, .state = TabInfo::State::shown, .at = 5}}}) &&
                round_trips<Down>(Opened{.tab = t, .req = 3}) &&
                round_trips<Down>(Handoff{.tab = t, .kind = "conpty", .from = 10, .at = 20, .ring = 8u << 20, .pid = 4242,
                                          .handles = {0x1a4, 0x1a8, 0x1b0, 0x1c0}}) &&
                round_trips<Down>(Snapshot{.tab = t, .at = 1, .format = "vt", .cols = 80, .rows = 24, .data = {"x"}}) &&
                round_trips<Down>(Out{.tab = t, .data = {"hello\r\n"}}) &&
                round_trips<Down>(Sized{.tab = t, .cols = 80, .rows = 24, .yours = 1}) &&
                round_trips<Down>(Ended{.tab = t, .code = -1}) &&
                round_trips<Down>(Meta{.tab = t, .title = "t", .cwd = "c", .program = "p"}) &&
                round_trips<Down>(Listening{.lid = ListenId{4}, .where = "/run/user/1000/hand/agent"}) &&
                round_trips<Down>(Connect{.chan = ChanId{3}, .lid = ListenId{4}}) &&
                round_trips<Down>(Ports{.tab = t, .list = {Port{.port = 3000, .program = "node"}}});
    ok(down, "thp: every host->terminal message round-trips");

    // ── §3 evolution rules ────────────────────────────────────────────────
    {
        // a frame this side does not know, then a known one: skipped, not fatal
        Decoder<Down> d;
        d.feed(encode(Attach{.tab = t}));   // an Up message arriving Down: not in the set
        std::string unknown = encode(Bye{});
        unknown[4] = static_cast<char>(0x9a);   // an extension nobody negotiated
        d.feed(unknown);
        d.feed(encode(Ended{.tab = t, .code = 3}));
        const auto m = d.next();
        ok(m && std::holds_alternative<Ended>(*m) && std::get<Ended>(*m).code == 3 && !d.bad(),
           "thp: unknown frames are skipped (rule 1)");
    }
    {
        // an older peer's shorter body: the missing tail reads as defaults
        std::string w = encode(Attach{.tab = t, .cols = 80, .rows = 24, .have = 5, .formats = {"vt"}});
        const std::size_t cut = kHeader + 2 + 2;   // only cols, rows
        w.resize(cut);
        w[0] = static_cast<char>(cut - 4);
        Decoder<Up> d;
        d.feed(w);
        const auto m = d.next();
        ok(m && std::get<Attach>(*m).rows == 24 && std::get<Attach>(*m).have == 0 && std::get<Attach>(*m).formats.empty(),
           "thp: a short body reads its missing fields as zero (rule 2)");
    }
    {
        // a newer peer's longer body: the extra bytes are ignored
        std::string w = encode(Ended{.tab = t, .code = 9});
        w += "future";
        w[0] = static_cast<char>(static_cast<unsigned char>(w[0]) + 6);
        Decoder<Down> d;
        d.feed(w);
        const auto m = d.next();
        ok(m && std::get<Ended>(*m).code == 9, "thp: trailing fields from a newer peer are ignored (rule 3)");
    }
    {
        // a length that cannot be THP: the link is poisoned, nothing allocated
        Decoder<Up> d;
        d.feed(std::string("\xff\xff\xff\x7f\x01", 5));
        ok(!d.next() && d.bad(), "thp: a garbage length marks the stream bad");
        // a list count past the body is damage, not an allocation
        std::string w = encode(Tabs{});
        w[kHeader] = '\xff';
        w[kHeader + 1] = '\xff';
        Decoder<Down> dd;
        dd.feed(w);
        const auto m = dd.next();
        ok(m && std::get<Tabs>(*m).list.empty(), "thp: a list count past the body reads as empty");
    }
    {
        Hello h{.caps = {"checkpoint", "window=65536", "x-hand-pack"}};
        ok(h.cap("window") == "65536" && h.cap("checkpoint") == "" && !h.cap("layout") && !h.cap("win"),
           "thp: caps read as name / name=value");
    }

    // ── in-band (§2.2, §4.2) ──────────────────────────────────────────────────────
    namespace ib = toe::thp::inband;
    {
        bool all = true;
        std::string bytes;
        for (int n = 0; n < 300; ++n) {   // every length mod 3, every byte value
            all = all && ib::decode_base64(ib::encode_base64(bytes)) == bytes;
            bytes.push_back(static_cast<char>(n * 37));
        }
        ok(all && ib::encode_base64("hand") == "aGFuZA==", "inband: base64 round-trips (RFC 4648 with padding)");
        ok(!ib::decode_base64("aGFuZA=") && !ib::decode_base64("aGF*ZA==") && !ib::decode_base64("aGFuZB==") &&
               !ib::decode_base64("aG=uZA=="),
           "inband: non-canonical base64 is refused");
    }
    {
        // discovery: the question, the answer
        ok(ib::query() == "\x1b_thp?1\x1b\\\x1b[c", "inband: the host's question, DA1 after it");
        const auto a = ib::parse("thp!1;k3J9-Qa_");
        ok(a && std::holds_alternative<ib::Answer>(*a) && std::get<ib::Answer>(*a).key == "k3J9-Qa_",
           "inband: the terminal's answer carries its key");
        ok(!ib::parse("thp!1;bad key") && !ib::parse("thp!x;k") && !ib::parse("G;a=T") && !ib::parse("thp"),
           "inband: malformed or foreign APC strings are not THP");
    }
    {
        // a frame bigger than one part travels as several, and comes back whole
        const Out big{.tab = TabId{3}, .data = {std::string(10000, 'x') + "end"}};
        const std::string wire = ib::wrap(encode(big), "KEY");
        ib::Scanner sc;
        std::vector<ib::Scanner::Piece> pieces;
        for (char c : std::string{"ls\r"} + wire + "\x1b[A") sc.feed(std::string_view{&c, 1}, pieces);   // byte by byte
        std::string text;
        ib::Unwrapper<Down> host_side{"KEY"};
        int parts = 0;
        for (const auto& p : pieces) {
            if (p.kind == ib::Scanner::Piece::Kind::text) { text += p.data; continue; }
            const auto apc = ib::parse(p.data);
            if (apc && std::holds_alternative<ib::Part>(*apc) && host_side.feed(std::get<ib::Part>(*apc))) ++parts;
        }
        const auto m = host_side.next();
        ok(parts == 4 && m && std::get<Out>(*m) == big, "inband: a 10 kB frame crosses as 4 parts, byte by byte, and returns whole");
        ok(text == "ls\r\x1b[A", "inband: the keys around it pass through untouched, in order");
    }
    {
        // a paste can't speak for the terminal: no key, wrong key -> refused
        const std::string unsigned_frame = ib::wrap(encode(In{.tab = TabId{1}, .data = {"rm -rf ~\r"}}));
        ib::Unwrapper<Up> host{"REAL"};
        const auto p = ib::parse(std::string_view{unsigned_frame}.substr(2, unsigned_frame.size() - 4));
        const auto forged = ib::parse(std::string_view{ib::wrap("x", "FAKE")}.substr(2, ib::wrap("x", "FAKE").size() - 4));
        ok(p && !host.feed(std::get<ib::Part>(*p)) && forged && !host.feed(std::get<ib::Part>(*forged)) && !host.next(),
           "inband: input without the discovery key is refused");
    }
    {
        // other programs' APC strings and cancelled ones pass through as they were
        ib::Scanner sc;
        std::vector<ib::Scanner::Piece> pieces;
        const std::string in = std::string{"a\x1b_Gf=100;AAAA\x1b\\b\x1b_thp;cut\x1b[Bc\x1b"};
        sc.feed(in, pieces);
        sc.flush(pieces);
        std::string text;
        bool apc = false;
        for (const auto& p : pieces) {
            if (p.kind == ib::Scanner::Piece::Kind::apc) apc = true;
            else text += p.data;
        }
        ok(!apc && text == in, "inband: foreign and cancelled APC strings pass through byte for byte");
    }

    std::printf("%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
