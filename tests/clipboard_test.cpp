// OSC 52 / OSC 5522 with a host that owns the clipboard (Config::clipboard_host):
// reads and writes come out as effects, replies are built to the spec, mode
// 5522 is recognised -- and none of it without the host.
#include <cstdio>
#include <string>
#include <vector>

#include "toe/term/update.hpp"

using namespace toe;
static int fails = 0;
static void ok(bool c, const char *n) {
    std::printf("%s %s\n", c ? "ok  " : "FAIL", n);
    if (!c) ++fails;
}
static std::string writes(const Cmds &cs) {
    std::string s;
    for (auto &c : cs)
        if (auto *w = std::get_if<WriteChild>(&c)) s += w->bytes;
    return s;
}
template <class T> static const T *first(const Cmds &cs) {
    for (auto &c : cs)
        if (auto *x = std::get_if<T>(&c)) return x;
    return nullptr;
}
static const std::string ST = "\x1b\\";

int main() {
    using term::base64;
    term::Config host;
    host.clipboard_host = true;
    {   // without a host: 5522 unknown, ignored; OSC 52 answered from the program's own store
        term::Config plain;
        term::Model m{plain, Extent{80, 24}};
        ok(writes(term::feed_output(m, "\x1b[?5522$p")) == "\x1b[?5522;0$y", "no host: DECRQM 5522 is not recognised");
        const Cmds c = term::feed_output(m, "\x1b]5522;type=read;" + base64("text/plain") + ST);
        ok(c.empty(), "no host: an OSC 5522 read is ignored");
        const Cmds q = term::feed_output(m, "\x1b]52;c;?\x07");
        ok(first<ClipboardRead>(q) == nullptr && writes(q) == "\x1b]52;c;\x07", "no host: OSC 52 query answered (empty) by toe itself");
    }
    term::Model m{host, Extent{80, 24}};
    ok(writes(term::feed_output(m, "\x1b[?5522$p")) == "\x1b[?5522;2$y", "host: DECRQM 5522 -> recognised, reset");
    (void)term::feed_output(m, "\x1b[?5522h");
    ok(m.screen.paste_events() && writes(term::feed_output(m, "\x1b[?5522$p")) == "\x1b[?5522;1$y", "DECSET 5522 turns paste events on");
    (void)term::feed_output(m, "\x1b[?5522l");
    ok(!m.screen.paste_events(), "...DECRST off");
    {   // OSC 52 query -> the host's
        const Cmds c = term::feed_output(m, "\x1b]52;c;?\x07");
        const auto *r = first<ClipboardRead>(c);
        ok(r && !r->kitty && r->targets == "c" && r->bel && !r->primary && writes(c).empty(), "OSC 52 query -> ClipboardRead, nothing written by toe");
        ok(term::osc52_reply("c", "hi", true) == "\x1b]52;c;aGk=\x07", "osc52_reply");
        const Cmds p = term::feed_output(m, "\x1b]52;p;?\x1b\\");
        ok(first<ClipboardRead>(p) && first<ClipboardRead>(p)->primary && !first<ClipboardRead>(p)->bel, "OSC 52 p: the primary selection, ST");
    }
    {   // xibe's read: images first, text last
        const std::string q = "\x1b]5522;type=read;aW1hZ2UvcG5nIGltYWdlL2pwZWcgaW1hZ2Uvd2VicCBpbWFnZS9naWYgdGV4dC9wbGFpbg==\x1b\\";
        const Cmds c = term::feed_output(m, q);
        const auto *r = first<ClipboardRead>(c);
        ok(r && r->kitty && r->mimes.size() == 5 && r->mimes[0] == "image/png" && r->mimes[4] == "text/plain" && r->pw.empty(),
           "OSC 5522 read -> ClipboardRead with its five types, in order");
        const Cmds l = term::feed_output(m, "\x1b]5522;type=read:id=a b!c;" + base64(".") + ST);
        ok(first<ClipboardRead>(l) && first<ClipboardRead>(l)->mimes == std::vector<std::string>{"."} && first<ClipboardRead>(l)->id == "abc",
           "a read of '.' (the list), its id cleaned to the allowed characters");
        const Cmds pw = term::feed_output(m, "\x1b]5522;type=read:loc=primary:pw=" + base64("s3cret") + ":name=" + base64("Paste event") + ";" + base64("text/plain") + ST);
        const auto *rp = first<ClipboardRead>(pw);
        ok(rp && rp->primary && rp->pw == "s3cret" && rp->name == "Paste event", "a read with a password and its name, from primary");
        const Cmds nn = term::feed_output(m, "\x1b]5522;type=read:pw=" + base64("s3cret") + ";" + base64("text/plain") + ST);
        ok(first<ClipboardRead>(nn) && first<ClipboardRead>(nn)->pw.empty(), "a password without a name counts as none");
        ok(term::feed_output(m, "\x1b]5522;type=read;dGV4dC9wbGFpbg\x1b\\").empty(), "an unpadded payload: the read is dropped");
        ok(term::feed_output(m, term::osc5522_read_reply({{"text/plain", "image/png text/plain"}})).empty() &&
               term::feed_output(m, term::osc5522_status("write", "DONE")).empty(),
           "a reply echoed back (it has a status) is not a request: no loop");
    }
    {   // the replies
        const std::string big(10000, 'x');
        const std::string r = term::osc5522_read_reply({{"text/plain", "hi"}, {"image/png", big}}, "id1");
        std::size_t data = 0;
        for (std::size_t p = 0; (p = r.find("status=DATA", p)) != std::string::npos; ++p) ++data;
        ok(r.starts_with("\x1b]5522;type=read:status=OK:id=id1\x1b\\") && data == 1 + 3 &&
               r.find("mime=" + base64("text/plain") + ":id=id1;aGk=\x1b\\") != std::string::npos &&
               r.ends_with("\x1b]5522;type=read:status=DONE:id=id1\x1b\\"),
           "read reply: OK, data in 4096-byte chunks per type (1 + 3), DONE, the id on each");
        const std::string ev = term::osc5522_paste_event({"text/plain", "image/png"}, "pw1");
        ok(ev == "\x1b]5522;type=read:status=OK:pw=" + base64("pw1") + ST + "\x1b]5522;type=read:status=DATA:mime=Lg==:pw=" + base64("pw1") + ";" +
                     base64("text/plain image/png") + ST + "\x1b]5522;type=read:status=DONE:pw=" + base64("pw1") + ST,
           "paste event: the types for mime '.', with the one-time password");
        ok(term::osc5522_status("read", "EPERM") == "\x1b]5522;type=read:status=EPERM\x1b\\", "a refusal");
    }
    {   // a write, in pieces, with an alias
        const std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + std::string(5000, '\x01');
        const std::string b = base64(png);
        Cmds all;
        const auto feed = [&](const std::string &s) { for (auto &c : term::feed_output(m, s)) all.push_back(c); };
        feed("\x1b]5522;type=write:id=w1" + ST);
        feed("\x1b]5522;type=wdata:mime=" + base64("image/png") + ";" + b.substr(0, 1001) + ST);   // split anywhere
        feed("\x1b]5522;type=wdata:mime=" + base64("image/png") + ";" + b.substr(1001) + ST);
        feed("\x1b]5522;type=wdata:mime=" + base64("text/plain") + ";" + base64("a picture") + ST);
        feed("\x1b]5522;type=walias:mime=" + base64("text/plain") + ";" + base64("UTF8_STRING STRING") + ST);
        ok(first<ClipboardWrite>(all) == nullptr, "a write is nothing until its end");
        feed("\x1b]5522;type=wdata" + ST);
        const auto *w = first<ClipboardWrite>(all);
        ok(w && w->items.size() == 2 && w->items[0].first == "image/png" && w->items[0].second == png && w->items[1].second == "a picture" &&
               w->aliases.size() == 2 && w->aliases[0] == std::pair<std::string, std::string>{"UTF8_STRING", "text/plain"} && w->id == "w1",
           "...then one ClipboardWrite: every type decoded whole, its aliases, its id");
        all.clear();
        feed("\x1b]5522;type=write" + ST);
        feed("\x1b]5522;type=wdata:mime=" + base64("text/plain") + ";aGk" + ST);   // three chars: not whole base64
        feed("\x1b]5522;type=wdata" + ST);
        ok(first<ClipboardWrite>(all) == nullptr && writes(all) == "\x1b]5522;type=write:status=EINVAL\x1b\\", "bad base64: EINVAL, and nothing written");
        all.clear();
        feed("\x1b]5522;type=wdata:mime=" + base64("text/plain") + ";aGk=" + ST);
        feed("\x1b]5522;type=wdata" + ST);
        ok(all.empty(), "after an error, packets wait for a new write");
        feed("\x1b]5522;type=write" + ST);
        feed("\x1b]5522;type=wdata:mime=" + base64("text/plain") + ";a b=" + ST);
        ok(writes(all) == "\x1b]5522;type=write:status=EINVAL\x1b\\", "whitespace in data: EINVAL at once");
    }
    {   // OSC 52 set still a SetClipboard; RIS turns paste events off
        const Cmds c = term::feed_output(m, "\x1b]52;c;aGk=\x07");
        ok(first<SetClipboard>(c) && first<SetClipboard>(c)->text == "hi", "OSC 52 set -> SetClipboard");
        (void)term::feed_output(m, "\x1b[?5522h\x1b" "c");
        ok(!m.screen.paste_events(), "RIS: paste events off");
    }
    std::printf("%s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
