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

#include <algorithm>
#include <cstdio>
#include <string>
#include <variant>
#include <vector>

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
              round_trips<Up>(Shut{.chan = ChanId{2}, .how = Shut::How::writes}) &&
              round_trips<Up>(Ping{.id = 1ull << 50}) && round_trips<Up>(Pong{.id = 9});
    ok(up, "thp: every terminal->host message round-trips");
    bool down = round_trips<Down>(Tabs{.list = {TabInfo{.id = 7, .title = "vim", .cwd = "/", .program = "vim", .cols = 80,
                                                        .rows = 24, .state = TabInfo::State::shown, .at = 5}}}) &&
                round_trips<Down>(Opened{.tab = t, .req = 3}) &&
                round_trips<Down>(Handoff{.tab = t, .kind = "conpty", .from = 10, .at = 20, .ring = 8u << 20, .pid = 4242,
                                          .handles = {0x1a4, 0x1a8, 0x1b0, 0x1c0}}) &&
                round_trips<Down>(Snapshot{.tab = t, .at = 1, .format = "vt", .cols = 80, .rows = 24, .data = {"x"}}) &&
                round_trips<Down>(Out{.tab = t, .data = {"hello\r\n"}}) &&
                round_trips<Down>(Sized{.tab = t, .cols = 80, .rows = 24}) &&
                round_trips<Down>(Ended{.tab = t, .code = -1}) &&
                round_trips<Down>(Meta{.tab = t, .title = "t", .cwd = "c", .program = "p"}) &&
                round_trips<Down>(Listening{.lid = ListenId{4}, .where = "/run/user/1000/hand/agent"}) &&
                round_trips<Down>(Connect{.chan = ChanId{3}, .lid = ListenId{4}}) &&
                round_trips<Down>(Ports{.tab = t, .list = {Port{.port = 3000, .program = "node"}}}) &&
                round_trips<Down>(Tabs{.list = {TabInfo{.id = 3, .cwd = "/src", .state = TabInfo::State::restored}}}) &&
                round_trips<Down>(Took{.tab = t, .upto = 12345}) &&
                round_trips<Down>(Mode{.tab = t, .flags = Mode::kLines | Mode::kSecret}) &&
                round_trips<Down>(Ping{.id = 2}) && round_trips<Down>(Pong{.id = 1ull << 50});
    ok(down, "thp: every host->terminal message round-trips");

    // ── megabytes: the decoder takes a big frame's bytes, it does not copy them ──
    // (a checkpoint or a snapshot is a screen with its history; the frame's body
    // becomes the message's `data` -- the same bytes whichever way it was read)
    {
        std::string big(3u << 20, '\0');
        for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>((i * 2654435761u) >> 24);
        const Checkpoint cp{.tab = t, .at = 1ull << 33, .format = "x-toe-pack-1", .data = {big}};
        const Out small{.tab = t, .data = {"tail"}};
        const Out mid{.tab = t, .data = {big.substr(0, 20000)}};   // (over what is taken, under what takes the buffer)
        bool same = round_trips<Up>(cp) && round_trips<Down>(mid) && round_trips<Down>(Snapshot{.tab = t, .at = 7, .format = "vt", .cols = 200, .rows = 50, .data = {big}});
        // alone in one feed; a byte at a time at its end; with a frame before and after
        {
            Decoder<Up> d;
            d.feed(encode(cp));
            const auto m = d.next();
            same = same && m && std::get<Checkpoint>(*m) == cp && !d.next() && d.pending().empty();
            d.feed(encode(Ack{.tab = t, .upto = 5}));   // (the decoder goes on after its buffer was taken)
            const auto a = d.next();
            same = same && a && std::get<Ack>(*a).upto == 5;
        }
        {
            const std::string w = encode(cp);
            Decoder<Up> d;
            d.feed(std::string_view{w}.substr(0, w.size() - 3));
            same = same && !d.next();
            for (std::size_t i = w.size() - 3; i < w.size(); ++i) d.feed(std::string_view{w}.substr(i, 1));
            const auto m = d.next();
            same = same && m && std::get<Checkpoint>(*m) == cp;
        }
        {
            Decoder<Down> d;
            const Snapshot snap{.tab = t, .at = 9, .format = "vt", .cols = 80, .rows = 24, .data = {big}};
            d.feed(encode(small) + encode(snap) + encode(mid) + encode(small));
            const auto a = d.next(), b = d.next(), c = d.next(), e = d.next();
            same = same && a && b && c && e && std::get<Out>(*a) == small && std::get<Snapshot>(*b) == snap && std::get<Out>(*c) == mid &&
                   std::get<Out>(*e) == small && !d.next() && !d.bad();
        }
        // one behind the other, as a window sends its tabs', read a slice at a time (and
        // slices of other sizes: the frame's end anywhere in one); what was fed and not
        // yet framed is every byte fed, whatever room was made for it
        for (const std::size_t slice : {std::size_t{1} << 20, std::size_t{70000}, std::size_t{4096} * 37 + 5}) {
            const Checkpoint cp2{.tab = TabId{9}, .at = 77, .format = "x-toe-pack-1", .data = {big.substr(1, (2u << 20) + 3)}};
            const std::string w = encode(Ack{.tab = t, .upto = 1}) + encode(cp) + encode(cp2) + encode(cp) + encode(Ack{.tab = t, .upto = 2}) + encode(cp2);
            Decoder<Up> d;
            std::vector<Up> got;
            std::size_t fed = 0, framed = 0;
            bool held = true;
            for (std::size_t at = 0; at < w.size(); at += slice) {
                d.feed(std::string_view{w}.substr(at, slice));
                fed = std::min(w.size(), at + slice);
                while (auto m = d.next()) {
                    framed += std::visit([](const auto& x) { return encode(x).size(); }, *m);
                    got.push_back(std::move(*m));
                }
                held = held && d.pending() == std::string_view{w}.substr(framed, fed - framed);
            }
            same = same && held && !d.bad() && got.size() == 6 && std::get<Ack>(got[0]).upto == 1 && std::get<Checkpoint>(got[1]) == cp &&
                   std::get<Checkpoint>(got[2]) == cp2 && std::get<Checkpoint>(got[3]) == cp && std::get<Ack>(got[4]).upto == 2 &&
                   std::get<Checkpoint>(got[5]) == cp2 && d.pending().empty();
        }
        // a frame decoded by hand from one kept (the caller's own): not taken from
        {
            Decoder<Up> d;
            d.feed(encode(cp));
            auto f = d.raw();
            const auto m = f ? decode<Up>(*f) : std::nullopt;
            same = same && f && m && std::get<Checkpoint>(*m) == cp && f->body.size() > big.size();
        }
        ok(same, "thp: a frame of megabytes comes out byte for byte: alone, in pieces, between other frames, one behind another, and from a frame its caller keeps");
    }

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
    {
        // records grow too (§3 `rec`): a list of an older, shorter TabInfo
        // and a newer, longer one -- each element read within its own length
        const TabInfo a{.id = 1, .title = "old", .cols = 80, .rows = 24, .at = 9, .place = "dev"};
        const TabInfo b{.id = 2, .title = "new", .cols = 100, .rows = 30, .at = 7};
        std::string body;
        wire::put(body, std::uint32_t{2});
        {   // a: an older peer's record, without its last field (place)
            std::string r;
            wire::put(r, a.id); wire::put(r, a.title); wire::put(r, a.cwd); wire::put(r, a.program);
            wire::put(r, a.cols); wire::put(r, a.rows); wire::put(r, a.state); wire::put(r, a.at);
            wire::put(body, static_cast<std::uint32_t>(r.size()));
            body += r;
        }
        {   // b: a newer peer's record, with a field this side does not know
            std::string r;
            wire::put_fields(r, b);
            wire::put(r, std::string{"from the future"});
            wire::put(body, static_cast<std::uint32_t>(r.size()));
            body += r;
        }
        std::string w;
        wire::header(w, Type::tabs, 0, body.size());
        w += body;
        Decoder<Down> d;
        d.feed(w);
        const auto m = d.next();
        const auto* t2 = m ? std::get_if<Tabs>(&*m) : nullptr;
        ok(t2 != nullptr && t2->list.size() == 2 && t2->list[0].title == "old" && t2->list[0].at == 9 &&
               t2->list[0].place.empty() && t2->list[1].title == "new" && t2->list[1].cols == 100 && t2->list[1].at == 7,
           "thp: a record in a list may be shorter (defaults) or longer (stepped over) than this side's");
        // a record length past the body is damage: the list reads as what came before it
        std::string cut = encode(Tabs{.list = {a, b}});
        const std::size_t first = kHeader + 4;   // the first record's length
        cut[first] = '\xff';
        cut[first + 1] = '\xff';
        Decoder<Down> dd;
        dd.feed(cut);
        const auto mm = dd.next();
        ok(mm && std::get<Tabs>(*mm).list.empty() && !dd.bad(), "thp: a record length past the body is damage, not a read past it");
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

    // ── hostile input (a host's codec faces any local process) ───────────────────
    {
        // a list whose count promises far more than the frame holds is damage
        // (no allocation); so is one of a million EMPTY strings, though the frame
        // holds it: no list in THP is that long, and it would build a million
        // objects. The longest list allowed decodes, reserving only as it arrives
        std::string body;
        wire::put(body, std::uint16_t{1});
        wire::put(body, std::string{"x"});
        wire::put(body, std::string{});
        wire::put(body, std::uint32_t{0xffffffffu});   // caps: 4 billion entries
        std::string f;
        wire::header(f, Type::hello, 0, body.size());
        f += body;
        Decoder<Up> d;
        d.feed(f);
        const auto m = d.next();
        ok(m && std::get<Hello>(*m).caps.empty() && !d.bad(), "fuzz: a list count past the frame reads as damage, not an allocation");

        const auto many = [&](std::uint32_t count) {
            std::string b;
            wire::put(b, std::uint16_t{1});
            wire::put(b, std::string{});
            wire::put(b, std::string{});
            wire::put(b, count);
            b.append(std::size_t{count} * 4, '\0');   // that many empty strings
            std::string fr;
            wire::header(fr, Type::hello, 0, b.size());
            fr += b;
            Decoder<Up> e;
            e.feed(fr);
            const auto h = e.next();
            return h && !e.bad() ? std::optional<std::size_t>{std::get<Hello>(*h).caps.size()} : std::nullopt;
        };
        ok(many(1u << 20) == std::size_t{0}, "fuzz: a list of a million elements is damage (kMaxList), though its frame holds it");
        ok(many(kMaxList) == std::size_t{kMaxList} && many(kMaxList + 1) == std::size_t{0}, "fuzz: ...the longest list allowed decodes; one more does not");
    }
    {
        // Random and mutated streams into both directions' decoders, in random
        // chunks: never a crash, never a frame past kMaxFrame, `bad` sticky --
        // and a frame with a sound length but a body of garbage costs only
        // itself: the next intact frame still decodes.
        std::uint64_t x = 0x9e3779b97f4a7c15ull;
        const auto rnd = [&] {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            return x;
        };
        const std::string sample[] = {
            encode(Hello{.who = "hand", .caps = {"handoff", "snap=vt"}}),
            encode(Open{.req = 1, .cols = 80, .rows = 24, .argv = {"sh"}, .env = {{"A", "b"}}}),
            encode(Attach{.tab = TabId{3}, .cols = 80, .rows = 24, .have = 77, .formats = {"vt"}}),
            encode(In{.tab = TabId{3}, .data = {"ls\r"}}),
            encode(Tabs{.list = {TabInfo{.id = 3, .title = "t", .cwd = "/", .program = "sh", .cols = 80, .rows = 24}}}),
            encode(Handoff{.tab = TabId{3}, .kind = "posix", .handles = {0, 1}}),
            encode(Snapshot{.tab = TabId{3}, .format = "vt", .cols = 80, .rows = 24, .data = {"\x1b[H"}}),
        };
        bool sound = true, resync = true;
        std::size_t messages = 0;
        for (int round = 0; round < 4000 && sound; ++round) {
            std::string stream;
            const int frames = 1 + static_cast<int>(rnd() % 6);
            for (int k = 0; k < frames; ++k) {
                std::string fr = sample[rnd() % std::size(sample)];
                switch (rnd() % 5) {
                    case 0: break;   // intact
                    case 1:          // flip bytes in the body, the length kept
                        if (fr.size() > kHeader)
                            for (int j = 0; j < 4; ++j) fr[kHeader + rnd() % (fr.size() - kHeader)] ^= static_cast<char>(rnd());
                        break;
                    case 2: fr[4] = static_cast<char>(rnd()); break;                // any type, known or not
                    case 3: fr.resize(kHeader + rnd() % (fr.size() - kHeader + 1)); // a short body ...
                        fr[0] = static_cast<char>(fr.size() - 4); fr[1] = fr[2] = fr[3] = 0;   // ... honestly framed
                        break;
                    case 4:                                                         // raw noise
                        fr.clear();
                        for (int j = 0, n = static_cast<int>(rnd() % 64); j < n; ++j) fr.push_back(static_cast<char>(rnd()));
                        break;
                }
                stream += fr;
            }
            Decoder<Up> u;
            Decoder<Down> d;
            for (std::size_t at = 0; at < stream.size();) {
                const std::size_t n = 1 + rnd() % 97;
                u.feed(std::string_view{stream}.substr(at, n));
                d.feed(std::string_view{stream}.substr(at, n));
                at += n;
                while (u.next()) ++messages;
                while (d.next()) ++messages;
                sound = sound && u.pending().size() <= stream.size() && d.pending().size() <= stream.size();
            }
            if (u.bad() && u.next()) sound = false;   // bad is sticky
        }
        // resync: [garbage body, sound length] [intact frame] -> the intact one
        for (int round = 0; round < 500; ++round) {
            std::string junk(1 + rnd() % 200, '\0');
            for (char& c : junk) c = static_cast<char>(rnd());
            std::string fr;
            wire::header(fr, static_cast<Type>(1 + rnd() % 0x7f), rnd(), junk.size());
            fr += junk;
            const std::string good = encode(In{.tab = TabId{9}, .data = {"after the junk"}});
            Decoder<Up> u;
            u.feed(fr + good);
            std::optional<Up> last;
            while (auto m = u.next()) last = std::move(m);
            const auto* in = last ? std::get_if<In>(&*last) : nullptr;
            resync = resync && !u.bad() && in != nullptr && in->data.data == "after the junk";
        }
        ok(sound && messages > 0, "fuzz: 4000 random/mutated streams, both directions, any chunking: no crash, bad is sticky");
        ok(resync, "fuzz: a frame of junk with a sound length costs only itself; the next frame decodes");
    }
    {
        // pending(): a frame cut anywhere, handed to a new decoder, decodes there
        const std::string w = encode(Checkpoint{.tab = TabId{5}, .at = 9, .format = "vt", .data = {std::string(5000, 'z')}});
        bool all = true;
        for (std::size_t cut = 0; cut <= w.size(); cut += 37) {
            Decoder<Up> a;
            a.feed(std::string_view{w}.substr(0, cut));
            if (a.next()) { all = false; break; }
            Decoder<Up> b;
            b.feed(a.pending());
            b.feed(std::string_view{w}.substr(cut));
            const auto m = b.next();
            all = all && m && std::get<Checkpoint>(*m).data.data.size() == 5000;
        }
        ok(all, "decoder: pending() carries a half-arrived frame to another decoder (a host's in-place upgrade)");
    }

    std::printf("%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
