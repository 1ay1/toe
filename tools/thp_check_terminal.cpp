// SPDX-License-Identifier: MIT
//
// thp-check --terminal -- does a terminal keep the Tab Hosting Protocol?
//
//     myterm:  reach the host whose command is  `thp-check --terminal`
//     python3 tools/thp_term.py -- thp-check --terminal
//
// The other half of thp-check. Here it is the HOST, on its stdin and stdout
// (§2.1), and the terminal that runs it is what is checked. It lists one tab,
// `thp-check`; the terminal shows it, and the tab's own screen says what
// holds as it is found out -- the same lines go to a file (--report PATH,
// default $TMPDIR/thp-check-terminal-<uid>.txt), because a terminal that
// fails early shows nothing.
//
// One thing it asks of the person: type `thp` when the tab says so, and take
// the tab back when the terminal offers it. Half way it drops the link on
// purpose: the terminal runs the command again, and what it attaches with is
// the heart of the protocol (§6).

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include "toe/thp/thp.hpp"

namespace {

using namespace toe::thp;
using Clock = std::chrono::steady_clock;

constexpr TabId kTab{1};
constexpr std::uint64_t kBase = 4096;   ///< where the tab's output starts: not 0, so an offset that was made up shows
constexpr long kFresh = 120;            ///< a dropped link is waited for this long (s); later is a new run
constexpr std::string_view kHead = "\x1b[1mthp-check\x1b[m: this tab is a THP host that checks the terminal showing it (docs/THP.md)\r\n\r\n";

const char* name_of(Type t) {
    switch (t) {
        case Type::hello: return "hello";
        case Type::open: return "open";
        case Type::attach: return "attach";
        case Type::in: return "in";
        case Type::size: return "size";
        case Type::ack: return "ack";
        case Type::checkpoint: return "checkpoint";
        case Type::detach: return "detach";
        case Type::end: return "end";
        case Type::layout: return "layout";
        case Type::claim: return "claim";
        case Type::ping: return "ping";
        case Type::pong: return "pong";
        case Type::error: return "error";
        case Type::bye: return "bye";
        default: return "(channels)";
    }
}

struct Judge {
    std::string report;
    std::FILE* trace = nullptr;   ///< --trace: every frame the terminal sent, as it came
    int patience = 1;
    // what was found
    std::vector<std::string> lines;
    int passed = 0, failed = 0, noted = 0;
    // the link
    Decoder<Up> in;
    bool eof = false;
    std::optional<Hello> hello;
    bool other_first = false;   ///< a frame came before `hello`
    std::vector<Attach> attaches;
    std::vector<Size> sizes;
    std::string typed;
    bool overacked = false;
    // the tab: its output from kBase on, and how far the terminal is
    std::string instance, who;
    std::string kept;
    std::uint64_t sent = kBase, acked = kBase, window = 1u << 20;
    bool shown = false;
    std::uint16_t cols = 80, rows = 24;

    [[nodiscard]] std::uint64_t end() const { return kBase + kept.size(); }
    [[nodiscard]] std::string left() const { return std::to_string(sent - acked) + " bytes sent and not acked, " + std::to_string(end() - sent) + " waiting for the window"; }

    // ── bytes ───────────────────────────────────────────────────────────────
    void raw(std::string_view b) {
        const auto by = Clock::now() + std::chrono::seconds(10 * patience);
        while (!b.empty() && !eof) {
            const ssize_t n = ::write(1, b.data(), b.size());
            if (n > 0) b.remove_prefix(static_cast<std::size_t>(n));
            else if (errno == EAGAIN && Clock::now() < by) {
                pollfd p{1, POLLOUT, 0};
                (void)::poll(&p, 1, 200);
            } else if (errno != EINTR) eof = true;   // gone, or it stopped reading
        }
    }
    template <Message M>
    void send(const M& m) { raw(encode(m)); }
    /// §7: never more than the window ahead of the terminal's acks.
    void flush() {
        while (shown && !eof && sent < end() && sent - acked < window) {
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>({end() - sent, window - (sent - acked), 16384}));
            send(Out{.tab = kTab, .data = {kept.substr(static_cast<std::size_t>(sent - kBase), n)}});
            sent += n;
        }
    }
    void print(std::string_view s) {
        kept += s;
        flush();
    }
    void take(const Up& m) {
        if (trace != nullptr) {
            std::fprintf(trace, "< %-10s", std::visit([](const auto& x) { return name_of(x.type); }, m));
            if (const auto* a = std::get_if<Attach>(&m)) std::fprintf(trace, " tab %llu  %ux%u  have %s", static_cast<unsigned long long>(a->tab), a->cols, a->rows, a->have == kNothing ? "nothing" : std::to_string(a->have).c_str());
            else if (const auto* k = std::get_if<Ack>(&m)) std::fprintf(trace, " tab %llu  upto %llu  (sent %llu)", static_cast<unsigned long long>(k->tab), static_cast<unsigned long long>(k->upto), static_cast<unsigned long long>(sent));
            else if (const auto* s = std::get_if<Size>(&m)) std::fprintf(trace, " tab %llu  %ux%u", static_cast<unsigned long long>(s->tab), s->cols, s->rows);
            else if (const auto* i = std::get_if<In>(&m)) std::fprintf(trace, " tab %llu  %zu bytes", static_cast<unsigned long long>(i->tab), i->data.data.size());
            else if (const auto* h = std::get_if<Hello>(&m)) {
                std::fprintf(trace, " version %u  who \"%s\"  caps", h->version, h->who.c_str());
                for (const std::string& c : h->caps) std::fprintf(trace, " %s", c.c_str());
            }
            std::fputc('\n', trace);
            std::fflush(trace);
        }
        if (!hello && !std::holds_alternative<Hello>(m)) other_first = true;
        if (const auto* h = std::get_if<Hello>(&m)) {
            if (!hello) hello = *h;
        } else if (const auto* a = std::get_if<Attach>(&m)) {
            attaches.push_back(*a);
        } else if (const auto* o = std::get_if<Open>(&m)) {   // it opens one instead of showing the one listed: the same tab
            send(Opened{.tab = kTab, .req = o->req});
        } else if (const auto* s = std::get_if<Size>(&m)) {
            if (s->tab == kTab && shown) sizes.push_back(*s);
        } else if (const auto* i = std::get_if<In>(&m)) {
            if (i->tab != kTab || !shown) return;   // §8: dropped
            typed += i->data.data;
            std::string echo;
            for (const char c : i->data.data)
                if (c >= ' ' && c < 0x7f) echo += c;
            print(echo);
        } else if (const auto* k = std::get_if<Ack>(&m)) {
            if (k->tab != kTab || !shown) return;
            if (k->upto > sent) overacked = true;
            else acked = std::max(acked, k->upto);
            flush();
        } else if (const auto* p = std::get_if<Ping>(&m)) {
            send(Pong{.id = p->id});
        } else if (const auto* d = std::get_if<Detach>(&m)) {
            if (d->tab == kTab) shown = false;
        } else if (std::holds_alternative<Bye>(m)) {
            eof = true;
        }
    }
    /// Read what the terminal says until `done`, for at most `ms`.
    template <class F>
    bool until(int ms, F done, bool scaled = true) {
        const auto by = Clock::now() + std::chrono::milliseconds(ms) * (scaled ? patience : 1);
        for (;;) {
            if (done()) return true;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(by - Clock::now()).count();
            if (eof || left <= 0) return false;
            pollfd p{0, POLLIN, 0};
            if (::poll(&p, 1, static_cast<int>(std::min<long long>(left, 200))) <= 0) continue;
            char buf[65536];
            const ssize_t n = ::read(0, buf, sizeof buf);
            if (n > 0) in.feed(std::string_view{buf, static_cast<std::size_t>(n)});
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) eof = true;
            while (auto m = in.next()) take(*m);
            if (in.bad()) eof = true;
        }
    }

    // ── what holds ──────────────────────────────────────────────────────────
    void line(const char* mark, const char* sec, const std::string& what, const std::string& detail) {
        char head[40];
        std::snprintf(head, sizeof head, "  %s  %-6s ", mark, sec);
        lines.push_back(head + what);
        if (!detail.empty()) lines.push_back("               (" + detail + ")");
        const bool bad = mark[0] == 'F';
        for (std::size_t i = lines.size() - (detail.empty() ? 1 : 2); i < lines.size(); ++i) print((bad ? "\x1b[31m" : "") + lines[i] + (bad ? "\x1b[m\r\n" : "\r\n"));
        save("INCOMPLETE: still running");
    }
    void ok(bool held, const char* sec, const std::string& what, const std::string& detail = {}) {
        line(held ? "ok  " : "FAIL", sec, what, held ? std::string{} : detail);
        (held ? passed : failed) += 1;
    }
    void note(const char* sec, const std::string& what) {
        line("note", sec, what, {});
        ++noted;
    }
    void save(const std::string& last) const {
        std::ofstream f(report, std::ios::trunc);
        f << "thp-check --terminal: THP draft 3 (protocol version " << kVersion << "), terminal `" << who << "`\n";
        for (const std::string& l : lines) f << l << '\n';
        f << last << '\n';
    }
    [[nodiscard]] std::string verdict() const {
        return std::string{failed == 0 ? "PASS" : "FAIL"} + ": " + std::to_string(passed) + " held, " + std::to_string(failed) + " failed, " + std::to_string(noted) + " notes";
    }

    // ── across the drop: a second run of this command is the same host ──────
    void keep() const {
        std::ofstream s(report + ".state", std::ios::trunc);
        s << "thp-check-terminal 1\n" << instance << '\n' << who << '\n'
          << acked << ' ' << cols << ' ' << rows << ' ' << passed << ' ' << failed << ' ' << noted << ' ' << window << '\n';
        for (const std::string& l : lines) s << l << '\n';
        std::ofstream(report + ".stream", std::ios::trunc | std::ios::binary) << kept;
    }
    bool resume() {
        struct stat st {};
        const std::string path = report + ".state";
        if (::stat(path.c_str(), &st) != 0 || std::time(nullptr) - st.st_mtime > kFresh * patience) return false;
        std::ifstream s(path);
        std::string magic, nums, l;
        if (!std::getline(s, magic) || magic != "thp-check-terminal 1" || !std::getline(s, instance) || !std::getline(s, who) || !std::getline(s, nums)) return false;
        std::istringstream n(nums);
        if (!(n >> acked >> cols >> rows >> passed >> failed >> noted >> window)) return false;
        while (std::getline(s, l)) lines.push_back(l);
        std::ifstream k(report + ".stream", std::ios::binary);
        kept.assign(std::istreambuf_iterator<char>{k}, {});
        sent = acked;
        return true;
    }
    void forget() const {
        (void)::unlink((report + ".state").c_str());
        (void)::unlink((report + ".stream").c_str());
    }
    int stop(const std::string& why) {
        save("INCOMPLETE: " + why);
        forget();
        return 2;
    }

    /// §6: `out` from `have` if this host holds that byte, the screen otherwise.
    void answer(const Attach& a) {
        if (a.cols > 0 && a.rows > 0) cols = a.cols, rows = a.rows;
        shown = true;
        if (a.have != kNothing && a.have >= kBase && a.have <= end()) {
            sent = a.have;
        } else {
            sent = end();
            send(Snapshot{.tab = kTab, .at = sent, .format = "vt", .cols = cols, .rows = rows, .data = {std::string{kHead} + kept}});
        }
        acked = sent;
        flush();
    }

    int run() {
        for (const int fd : {0, 1}) (void)::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
        const bool again = resume();
        if (!again) {
            char token[40];
            std::snprintf(token, sizeof token, "%llx%x", static_cast<unsigned long long>(std::time(nullptr)), static_cast<unsigned>(::getpid()));
            instance = token;
        }
        // §4.1: nothing is sent until the terminal has spoken
        const bool greeted = until(10000, [&] { return hello.has_value() || other_first; });
        if (!again) {
            if (hello) who = hello->who;
            ok(greeted && !other_first, "§4.1", "the terminal speaks first, and `hello` is its first frame",
               other_first ? "another frame came before its hello" : "nothing came in 10 s: a host may wait for the terminal's hello for ever");
        }
        if (!hello) return stop("the terminal said no `hello`");
        const bool v2 = hello->version >= 2;
        if (!again) {
            ok(hello->version >= 1 && !hello->who.empty(), "§5", "its `hello` says a version and who it is", "version " + std::to_string(hello->version) + ", who \"" + hello->who + "\"");
            if (const auto w = hello->cap("window")) window = std::clamp<std::uint64_t>(std::strtoull(std::string{*w}.c_str(), nullptr, 10), 4096, 4u << 20);
            else note("§7", "no `window=` in its caps: 1 MiB is assumed");
            if (!v2) note("§4.4", "it says version " + std::to_string(hello->version) + ": what only version 2 asks is noted, not counted");
        }
        send(Hello{.who = "thp-check 0.1", .place = "thp-check", .caps = {"snap=vt", "instance=" + instance}});
        send(Tabs{.list = {TabInfo{.id = 1, .title = "thp-check", .program = "thp-check", .cols = cols, .rows = rows}}});

        if (!again) {
            if (!until(60000, [&] { return !attaches.empty(); })) return stop("no `attach` for the tab it was listed (60 s): show the tab named thp-check");
            const Attach a = attaches.back();
            ok(a.tab == kTab, "§5", "`attach` names a tab the host listed", "tab " + std::to_string(static_cast<std::uint64_t>(a.tab)));
            if (a.tab != kTab) return stop("it attached a tab that is not there");
            ok(a.have == kNothing, "§6", "`have` is nothing for a tab it never showed",
               "have = " + std::to_string(a.have) + ": offsets mean something within one `instance` only");
            ok(a.formats.empty() || std::ranges::find(a.formats, "vt") != a.formats.end(), "§6", "it reads `vt` snapshots", "`attach.formats` lists others, and not vt");
            if (a.cols > 0 && a.rows > 0) cols = a.cols, rows = a.rows;
            else note("§5", "its `attach` names no size: 80x24 it is");
            // the screen, made for another size than it asked for (§8 rule 3)
            const std::uint16_t other = rows > 4 ? rows - 1 : rows + 1;
            shown = true;
            send(Snapshot{.tab = kTab, .at = kBase, .format = "vt", .cols = cols, .rows = other, .data = {std::string{kHead}}});
            const bool said = until(3000, [&] { return !sizes.empty(); });
            const std::string rule3 = "a snapshot made for another size (" + std::to_string(cols) + "x" + std::to_string(other) + ") is answered with `size`";
            if (v2 || said) ok(said, "§8", rule3, "no `size` in 3 s: the tab would stay at a size that is not the terminal's");
            else note("§8", "not so: " + rule3);
            if (said) cols = std::clamp<std::uint16_t>(sizes.back().cols, 2, 1000), rows = std::clamp<std::uint16_t>(sizes.back().rows, 1, 500);
            // a whole window: this host stops there, and only an ack lets it go on
            std::string pad;
            while (pad.size() + 3 <= window) pad += "\x1b[m";
            print(pad);
            const bool open = until(20000, [&] { return sent == end() && end() - acked <= window / 2; });
            ok(open, "§7", "a whole window of output (" + std::to_string(window >> 10) + " KiB) is read and acked: half of it or less is left unacked", left() + " after 20 s: this host could soon send it no more");
            if (eof) return stop("the link ended");
            typed.clear();
            print("\r\n  type  \x1b[1mthp\x1b[m  here: ");
            if (until(20000, [&] { return typed.find("thp") != std::string::npos; })) {
                print("\r\n");
                ok(true, "§5", "`in` carries what is typed");
            } else {
                print("\r\n");
                note("§5", "nothing was typed in 20 s: `in` is not checked");
            }
            print("\r\n  the link drops now. A terminal keeps its screen, comes back, and carries on (§6).\r\n\r\n");
            if (eof) return stop("the link ended");
            keep();   // (how much of it the terminal reads before the link goes is its own: `have` may be anywhere from acked to sent)
            save("INCOMPLETE: the link was dropped on purpose (§6), and the terminal has not come back yet");
            return 0;
        }

        // ── the same host, the link after ───────────────────────────────────
        const std::uint64_t had = acked;
        if (!until(30000, [&] { return !attaches.empty(); })) return stop("it came back and said hello, but did not attach the tab it showed (30 s)");
        {
            const Attach a = attaches.back();
            const std::string sums = "have = " + (a.have == kNothing ? std::string{"nothing"} : std::to_string(a.have)) + "; it had acked " + std::to_string(had) + " and was sent " + std::to_string(end());
            if (a.have == kNothing) ok(false, "§6", "after the link dropped it attaches with `have`", "have = nothing: every reconnect repaints from a snapshot (level 2, §12)");
            else ok(a.tab == kTab && a.have >= had && a.have <= end(), "§6", "after the link dropped it attaches with `have`: the byte it had read up to", sums);
            answer(a);
            // more than half a window from there: an ack must come, and it counts on from `have`
            std::string pad;
            while (pad.size() < window / 2 + 4096) pad += "\x1b[m";
            print(pad);
            const bool on = until(20000, [&] { return sent == end() && end() - acked <= window / 2; });
            ok(on, "§6", "...and `out` goes on from there: its acks count on from that byte", left() + " after 20 s");
        }
        // §8: taken
        print("\r\n  this tab is taken from the terminal now (`error` 5). It says so, offers it back, and waits for you.\r\n");
        attaches.clear();
        send(Error{.tab = kTab, .code = code::taken, .text = "thp-check took this tab, to see what its terminal does"});
        shown = false;
        const bool grabbed = until(2000, [&] { return !attaches.empty(); }, false);
        ok(!grabbed, "§8", "sent `error` 5, it does not take the tab back by itself", "it attached again within 2 s: two such terminals trade a tab for ever");
        if (eof) return stop("the link ended");
        if (grabbed || until(30000, [&] { return !attaches.empty(); })) {
            if (!grabbed) ok(true, "§8", "...and has it back when its user says so");
            answer(attaches.back());
        } else {
            note("§8", "the tab was not taken back in 30 s (a key, a click: the terminal's own way)");
        }
        ok(!overacked, "§7", "no `ack` named a byte that was never sent");
        print("\r\n\x1b[1m" + verdict() + "\x1b[m\r\n");
        save(verdict());
        forget();
        if (shown) send(Ended{.tab = kTab, .code = failed == 0 ? 0 : 1});
        send(Tabs{});
        (void)until(600000, [&] { return eof; }, false);   // a link is the terminal's to close
        return failed == 0 ? 0 : 1;
    }
};

}  // namespace

int check_terminal(int argc, char** argv) {
    Judge j;
    bool trace = false;
    const char* tmp = std::getenv("TMPDIR");
    j.report = std::string{tmp != nullptr && *tmp != '\0' ? tmp : "/tmp"} + "/thp-check-terminal-" + std::to_string(::getuid()) + ".txt";
    for (int i = 0; i < argc; ++i) {
        if (std::string_view{argv[i]} == "--report" && i + 1 < argc) j.report = argv[++i];
        else if (std::string_view{argv[i]} == "--trace") trace = true;
        else {
            std::fputs("usage: thp-check --terminal [--report PATH] [--trace]\n"
                       "A THP host on stdin/stdout that checks the terminal reaching it (docs/THP.md §12.3).\n"
                       "  --report PATH  where what holds is written (the tab shows it too)\n"
                       "  --trace        every frame the terminal sends, in PATH.trace\n",
                       stderr);
            return 2;
        }
    }
    if (trace) j.trace = std::fopen((j.report + ".trace").c_str(), "a");
    if (const char* p = std::getenv("THP_CHECK_PATIENCE"); p != nullptr) j.patience = std::clamp(std::atoi(p), 1, 60);
    return j.run();
}
