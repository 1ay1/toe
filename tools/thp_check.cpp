// SPDX-License-Identifier: MIT
//
// thp-check -- does a host keep the Tab Hosting Protocol (docs/THP.md)?
//
//     thp-check [-v] -- <command that speaks THP on its stdio>
//     thp-check -- thp-host --stdio
//     thp-check -- ssh dev thp-host --stdio
//
// It is a terminal with no window: it runs the command once per link (§2.1:
// a host's stdio entry point), opens tabs running small /bin/sh programs
// whose output it can predict, and holds the host to what the spec says a
// terminal may rely on -- byte for byte where the spec is byte for byte
// (offsets, resume, the window), and by reading the host's snapshots with a
// real emulator where it is about screens. Each line names the section it
// checks. Exit 0: every MUST held.
//
// It leaves nothing behind: every tab it opens it ends.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include "toe/term/update.hpp"
#include "toe/thp/thp.hpp"

namespace {

using namespace toe::thp;
using Clock = std::chrono::steady_clock;

bool verbose = false;
int patience = 1;   ///< THP_CHECK_PATIENCE: every wait for the host is this many times longer
std::vector<std::string> host_argv;
int failed = 0, passed = 0, noted = 0;

void ok(bool held, const char* sec, const std::string& what, const std::string& detail = {}) {
    std::printf("  %s  %-6s %s\n", held ? "ok  " : "FAIL", sec, what.c_str());
    if (!held && !detail.empty()) std::printf("               (%s)\n", detail.c_str());
    (held ? passed : failed) += 1;
}
/// Not a MUST (a SHOULD, a MAY, or something only a newer version promises): said, not counted.
void note(const char* sec, const std::string& what) {
    std::printf("  note  %-6s %s\n", sec, what.c_str());
    ++noted;
}

/// What one tab's stream brought on one link.
struct Seen {
    std::uint64_t base = 0;   ///< the offset `out` counts from: 0, a snapshot's `at`, or the `have` we asked with
    std::string out;          ///< the `out` bytes since
    std::optional<Snapshot> snap;
    int snaps = 0;
    std::size_t out_total = 0;   ///< every `out` byte since the last expect()
    std::vector<Error> errors;
    std::optional<std::uint64_t> took;
    bool took_first = false;     ///< `took` came before any snapshot or out
    std::optional<std::int32_t> ended;
    struct Mark { std::uint64_t at; int cols, rows; };
    std::vector<Mark> marks;     ///< `sized`, with the offset each arrived at (§8.1)
    [[nodiscard]] std::uint64_t at() const { return base + out.size(); }
    [[nodiscard]] std::string bytes() const { return (snap ? snap->data.data : std::string{}) + out; }
    [[nodiscard]] bool streamed() const { return snaps > 0 || !out.empty(); }
};

/// One link: the host's command, its stdin and stdout.
struct Link {
    pid_t pid = -1;
    int to = -1, from = -1;
    Decoder<Down> in;
    bool eof = false;
    std::optional<Type> first;   ///< the first frame's type
    std::optional<Hello> hello;
    std::optional<Tabs> tabs;
    int tabs_count = 0;
    std::vector<Opened> opened;
    std::vector<std::uint64_t> pongs;
    std::map<std::uint64_t, Seen> tab;

    Link() = default;
    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;
    ~Link() { close(); }

    bool start() {
        int a[2], b[2];
        if (::pipe(a) != 0 || ::pipe(b) != 0) return false;
        pid = ::fork();
        if (pid == 0) {
            ::dup2(a[0], 0);
            ::dup2(b[1], 1);
            if (!verbose) {
                const int null = ::open("/dev/null", O_WRONLY);
                if (null >= 0) ::dup2(null, 2);
            }
            for (int fd = 3; fd < 256; ++fd) ::close(fd);
            std::vector<char*> argv;
            for (std::string& s : host_argv) argv.push_back(s.data());
            argv.push_back(nullptr);
            ::execvp(argv[0], argv.data());
            ::_exit(127);
        }
        ::close(a[0]);
        ::close(b[1]);
        to = a[1];
        from = b[0];
        return pid > 0;
    }
    void close() {
        if (to >= 0) ::close(to);
        if (from >= 0) ::close(from);
        to = from = -1;
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            (void)::waitpid(pid, nullptr, 0);
            pid = -1;
        }
    }
    void raw(std::string_view bytes) {
        while (!bytes.empty() && to >= 0) {
            const ssize_t n = ::write(to, bytes.data(), bytes.size());
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                return;
            }
            bytes.remove_prefix(static_cast<std::size_t>(n));
        }
    }
    template <Message M> void send(const M& m) { raw(encode(m)); }

    /// The stream of `t` starts over: we attach with `have` (kNothing: from whatever the host sends).
    void expect(std::uint64_t t, std::uint64_t have) {
        Seen& s = tab[t];
        s = Seen{};
        s.base = have == kNothing ? 0 : have;
    }

    void take(const Down& m) {
        std::visit(overload{
                       [&](const Hello& h) { hello = h; },
                       [&](const Tabs& t) { tabs = t; ++tabs_count; },
                       [&](const Opened& o) { opened.push_back(o); },
                       [&](const Snapshot& s) {
                           Seen& t = tab[static_cast<std::uint64_t>(s.tab)];
                           t.snap = s;
                           ++t.snaps;
                           t.base = s.at;
                           t.out.clear();
                       },
                       [&](const Out& o) {
                           Seen& t = tab[static_cast<std::uint64_t>(o.tab)];
                           t.out += o.data.data;
                           t.out_total += o.data.data.size();
                       },
                       [&](const Took& k) {
                           Seen& t = tab[static_cast<std::uint64_t>(k.tab)];
                           if (!t.took) t.took_first = !t.streamed();
                           t.took = k.upto;
                       },
                       [&](const Ended& e) { tab[static_cast<std::uint64_t>(e.tab)].ended = e.code; },
                       [&](const Sized& z) {
                           Seen& t = tab[static_cast<std::uint64_t>(z.tab)];
                           t.marks.push_back({t.at(), z.cols, z.rows});
                       },
                       [&](const Error& e) { tab[static_cast<std::uint64_t>(e.tab)].errors.push_back(e); },
                       [&](const Pong& p) { pongs.push_back(p.id); },
                       [&](const Ping& p) { send(Pong{.id = p.id}); },
                       [](const auto&) {},
                   },
                   m);
    }
    /// Read what there is, for at most `ms`.
    void pump(int ms) {
        if (from < 0 || eof) {
            if (ms > 0) ::poll(nullptr, 0, ms);
            return;
        }
        pollfd p{from, POLLIN, 0};
        if (::poll(&p, 1, ms) <= 0) return;
        char buf[65536];
        const ssize_t n = ::read(from, buf, sizeof buf);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
            eof = true;
            return;
        }
        in.feed(std::string_view{buf, static_cast<std::size_t>(n)});
        while (auto f = in.raw()) {
            if (!first) first = f->type;
            if (auto m = decode<Down>(*f)) take(*m);
        }
        if (in.bad()) eof = true;
    }
    [[nodiscard]] const TabInfo* listed(std::uint64_t id) const {
        if (!tabs) return nullptr;
        for (const TabInfo& t : tabs->list)
            if (t.id == id) return &t;
        return nullptr;
    }
    [[nodiscard]] const Error* error(std::uint64_t t, std::uint32_t code) const {
        const auto s = tab.find(t);
        if (s == tab.end()) return nullptr;
        for (const Error& e : s->second.errors)
            if (e.code == code) return &e;
        return nullptr;
    }
};

/// Pump the links until `done`, for at most `ms`.
bool until(std::initializer_list<Link*> links, const std::function<bool()>& done, int ms) {
    const auto by = Clock::now() + std::chrono::milliseconds(ms) * patience;
    for (;;) {
        for (Link* l : links) l->pump(0);
        if (done()) return true;
        if (Clock::now() >= by) return false;
        for (Link* l : links) l->pump(static_cast<int>(10 / links.size()) + 1);
    }
}
/// Read on for `ms`, whatever comes (a pause: patience does not stretch it).
void settle(std::initializer_list<Link*> links, int ms) {
    const auto by = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < by)
        for (Link* l : links) l->pump(static_cast<int>(10 / links.size()) + 1);
}

/// The screen (and history) `bytes` draw on a `cols` x `rows` terminal, as text.
std::string screen(std::string_view bytes, int cols, int rows) {
    toe::term::Model m{toe::term::Config{}, toe::Extent{cols > 0 ? cols : 80, rows > 0 ? rows : 24}};
    (void)toe::term::feed_output(m, bytes);
    const auto& s = m.screen;
    std::string text;
    const std::int64_t n = s.viewport_to_abs(0) + s.scroll_offset() + s.size().rows;
    for (std::int64_t r = 0; r < n; ++r) {
        std::string line;
        for (const auto& c : s.abs_row_cells(r)) line.push_back(c.cp > 0 && c.cp < 0x80 ? static_cast<char>(c.cp) : ' ');
        while (!line.empty() && line.back() == ' ') line.pop_back();
        text += line + "\n";
    }
    return text;
}
/// What a terminal shows for a tab on this link: its snapshot read at the snapshot's size (§8), then its output.
std::string shown(const Seen& s) { return screen(s.bytes(), s.snap ? s.snap->cols : 80, s.snap ? s.snap->rows : 24); }

/// "tick-1\r\ntick-2\r\n..." with no gap and no repeat, from 1. Returns the last whole number, or -1.
long ticks(std::string_view all) {
    long want = 1;
    while (!all.empty()) {
        const auto nl = all.find("\r\n");
        if (nl == std::string_view::npos) {   // a last line still arriving: it must be the start of the next
            const std::string next = "tick-" + std::to_string(want);
            return std::string_view{next}.starts_with(all) ? want - 1 : -1;
        }
        if (all.substr(0, nl) != "tick-" + std::to_string(want)) return -1;
        all.remove_prefix(nl + 2);
        ++want;
    }
    return want - 1;
}

constexpr const char* kEcho = "stty -echo 2>/dev/null; printf 'thp-ready\\n'; while IFS= read -r l; do case \"$l\" in size) stty size;; "
                              "bye) exit 7;; *) printf 'got:%s\\n' \"$l\";; esac; done";
constexpr const char* kTick = "i=0; while :; do i=$((i+1)); echo tick-$i; sleep 0.1; done";
constexpr const char* kSizes = "i=0; while :; do i=$((i+1)); echo \"n$i $(stty size)\"; sleep 0.05; done";
constexpr const char* kFlood = "yes thp-flood-thp-flood-thp-flood-thp-flood-thp-flood-thp-flood";
constexpr std::uint64_t kWindow = 262144;

/// A link that has said hello and heard the host's.
bool greet(Link& l, std::vector<std::string> caps = {}) {
    if (!l.start()) return false;
    caps.push_back("window=" + std::to_string(kWindow));
    l.send(Hello{.who = "thp-check", .place = "check", .caps = std::move(caps)});
    return until({&l}, [&] { return l.hello && l.tabs; }, 15000);
}
std::uint64_t open_tab(Link& l, std::uint32_t req, const char* script) {
    l.send(Open{.req = req, .cols = 80, .rows = 24, .argv = {"/bin/sh", "-c", script}});
    (void)until({&l}, [&] { return !l.opened.empty() && l.opened.back().req == req; }, 5000);
    return !l.opened.empty() && l.opened.back().req == req ? static_cast<std::uint64_t>(l.opened.back().tab) : 0;
}
bool has(const Seen& s, std::string_view what) { return s.bytes().find(what) != std::string::npos; }

/// kSizes prints `n<i> <rows> <cols>` lines: how many whole lines the stream holds, and how many
/// of them say another size than the mark they arrived under (§8.1).
std::pair<int, int> under_marks(const Seen& s) {
    int lines = 0, wrong = 0;
    std::size_t from = s.out.find("\r\n");   // (the stream may start inside a line)
    while (from != std::string::npos) {
        from += 2;
        const std::size_t end = s.out.find("\r\n", from);
        if (end == std::string::npos) break;
        const std::string line = s.out.substr(from, end - from);
        int i = 0, rows = 0, cols = 0;
        if (std::sscanf(line.c_str(), "n%d %d %d", &i, &rows, &cols) == 3) {
            const Seen::Mark* m = nullptr;
            for (const Seen::Mark& x : s.marks)
                if (x.at <= s.base + from) m = &x;
            ++lines;
            if (m == nullptr || m->cols != cols || m->rows != rows) ++wrong;
        }
        from = end;
    }
    return {lines, wrong};
}

/// §8 rule 2: a snapshot says the size it is for. A host with an emulator makes it for the size
/// asked; one without serves a terminal's checkpoint as it was given, and the terminal rewraps.
void sized_for(const Seen& s, int cols, int rows, const std::string& what) {
    if (!s.snap) return;
    const std::string is = std::to_string(s.snap->cols) + "x" + std::to_string(s.snap->rows);
    ok(s.snap->cols > 0 && s.snap->rows > 0, "§8", what, "it says " + is);
    if (s.snap->cols > 0 && s.snap->rows > 0 && (s.snap->cols != cols || s.snap->rows != rows))
        note("§8", "...for " + is + ", not the " + std::to_string(cols) + "x" + std::to_string(rows) + " asked: the terminal rewraps it (rule 3)");
}

int run() {
    // ── §4.1, §5: a link starts ─────────────────────────────────────────────
    Link a;
    const bool up = greet(a);
    ok(up && a.first == Type::hello, "§4.1", "the host's first frame is `hello`, and `tabs` follows it",
       !up ? "no hello and tabs within 15 s: is the command a THP host's stdio entry point?" : "another frame came first");
    if (!up) return 1;
    const int version = a.hello->version;
    const bool v2 = version >= 2;
    std::string caps;
    for (const std::string& c : a.hello->caps) caps += (caps.empty() ? "" : " ") + c;
    std::printf("        host: %s · place \"%s\" · version %d\n        caps: %s\n", a.hello->who.c_str(), a.hello->place.c_str(), version, caps.c_str());
    const auto cap = [&](std::string_view name) { return a.hello->cap(name).has_value(); };
    if (const auto s = a.hello->cap("snap"); s && s->find("vt") == std::string_view::npos) ok(false, "§6", "`vt` is among the snapshot formats the host lists");

    // ── level 1: show ───────────────────────────────────────────────────────
    const std::uint64_t t = open_tab(a, 1, kEcho);
    ok(t != 0 && a.opened.back().error.empty(), "§5", "`open` is answered by `opened` with the request's number and a new tab id",
       a.opened.empty() ? "no `opened`" : a.opened.back().error);
    if (t == 0) return 1;
    ok(until({&a}, [&] { return a.listed(t) != nullptr; }, 3000), "§4.1", "`tabs` is sent again when the list changes: the new tab is in it");
    a.expect(t, kNothing);
    a.send(Attach{.tab = TabId{t}, .cols = 80, .rows = 24, .formats = {"vt"}});
    const bool ready = until({&a}, [&] { return has(a.tab[t], "thp-ready"); }, 5000);
    ok(ready, "§6", "`attach` with nothing held brings the tab's output from its start (a `vt` snapshot, or `out` from 0)");
    if (!ready) return 1;
    if (a.tab[t].snap) ok(a.tab[t].snap->format == "vt", "§6", "a terminal that lists only `vt` is sent a `vt` snapshot", a.tab[t].snap->format);
    if (v2) sized_for(a.tab[t], 80, 24, "the snapshot says the size it is made for");
    if (a.tab[t].took) ok(a.tab[t].took_first, "§5.2", "`took` comes before any snapshot or output of the attach");
    else note("§5.2", "no `took` on attach: keys lost in flight cannot be told (level 5)");
    a.send(In{.tab = TabId{t}, .data = {"abc\n"}});
    ok(until({&a}, [&] { return has(a.tab[t], "got:abc"); }, 3000), "§5", "`in` reaches the program, and what it prints comes back as `out`");
    a.send(Size{.tab = TabId{t}, .cols = 100, .rows = 30});
    a.send(In{.tab = TabId{t}, .data = {"size\n"}});
    ok(until({&a}, [&] { return has(a.tab[t], "30 100"); }, 3000), "§8", "`size` sets the program's tty size (it reads 30 rows, 100 columns)");

    // ── §3: the rules that keep versions additive ───────────────────────────
    {
        std::string unknown;
        wire::header(unknown, static_cast<Type>(0x7d), t, 3);
        a.raw(unknown + "xyz");
        std::string longer = encode(Size{.tab = TabId{t}, .cols = 97, .rows = 31});
        longer[0] = static_cast<char>(longer[0] + 3);
        a.raw(longer + "\x01\x02\x03");
        a.send(In{.tab = TabId{t}, .data = {"size\n"}});
        ok(until({&a}, [&] { return has(a.tab[t], "31 97"); }, 3000) && !a.eof, "§3",
           "a frame of an unknown type is skipped, and trailing bytes of a known one are ignored: the link lives and the size took");
    }
    {
        const std::uint64_t nobody = 0x7ffffffffffffff0ull;
        a.send(Attach{.tab = TabId{nobody}, .cols = 80, .rows = 24, .formats = {"vt"}});
        const bool said = until({&a}, [&] { return !a.tab[nobody].errors.empty(); }, 3000);
        ok(said && (!v2 || a.tab[nobody].errors.front().code == code::no_tab), "§5.4", "attaching a tab that does not exist is answered with `error` 1, on that tab",
           said ? "code " + std::to_string(a.tab[nobody].errors.front().code) : "no error came");
    }
    if (cap("ping")) {
        a.send(Ping{.id = 0x7468702d636865ull});
        ok(until({&a}, [&] { return !a.pongs.empty() && a.pongs.back() == 0x7468702d636865ull; }, 3000), "§7.1", "`ping` is answered with `pong`, same id");
    } else {
        note("§7.1", "the host does not list `ping`: a stalled link is noticed only by its transport (level 5)");
    }

    // ── §8: one terminal per tab ────────────────────────────────────────────
    Link b;
    if (greet(b)) {
        b.expect(t, kNothing);
        b.send(Attach{.tab = TabId{t}, .cols = 80, .rows = 24, .formats = {"vt"}});
        const bool took_it = until({&a, &b}, [&] { return b.tab[t].streamed() && a.error(t, code::taken) != nullptr; }, 4000);
        ok(took_it, "§8", "a second link's `attach` takes the tab: the first is sent `error` 5 for it",
           b.tab[t].streamed() ? "the first link was not told" : "the second link was sent nothing");
        ok(shown(b.tab[t]).find("got:abc") != std::string::npos, "§6", "...and the second link's screen holds what the program printed before it came");
        if (v2 && b.tab[t].snap) sized_for(b.tab[t], 80, 24, "...as a snapshot that says its size (the tab was 97x31 a moment ago, this link asked for 80x24)");
        else if (v2) ok(false, "§8", "an attach that changes the tab's size is answered with a snapshot, not with bytes drawn for the old size");
        a.send(In{.tab = TabId{t}, .data = {"from-a\n"}});
        b.send(In{.tab = TabId{t}, .data = {"from-b\n"}});
        const bool mine = until({&a, &b}, [&] { return has(b.tab[t], "got:from-b"); }, 3000);
        settle({&a, &b}, 150);
        ok(mine && !has(b.tab[t], "got:from-a"), "§8", "...and from then on the first link's `in` is dropped: only the link that shows a tab types into it");
        // ── §5.1: a link's end never ends a tab ─────────────────────────────
        b.close();
        const bool freed = until({&a}, [&] { return a.listed(t) != nullptr && a.listed(t)->state == TabInfo::State::free; }, 4000);
        a.expect(t, kNothing);
        a.send(Attach{.tab = TabId{t}, .cols = 80, .rows = 24, .formats = {"vt"}});
        a.send(In{.tab = TabId{t}, .data = {"still\n"}});
        ok(freed && until({&a}, [&] { return has(a.tab[t], "got:still"); }, 4000), "§5.1",
           "a link that dies detaches its tabs and ends none: the tab is listed free, and its program answers the next terminal",
           freed ? "the program did not answer" : "the tab was not listed as free");
    } else {
        ok(false, "§2.1", "the command can be run a second time, as a second link to the same host");
    }

    // ── level 2: resume ─────────────────────────────────────────────────────
    const std::uint64_t k = open_tab(a, 2, kTick);
    if (k != 0) {
        a.expect(k, kNothing);
        a.send(Attach{.tab = TabId{k}, .cols = 80, .rows = 24, .formats = {"vt"}});
        (void)until({&a}, [&] { return a.tab[k].snaps == 0 && a.tab[k].out.find("tick-3\r\n") != std::string::npos; }, 5000);
        const std::string before = a.tab[k].out;
        const std::uint64_t have = a.tab[k].at();
        const bool from0 = a.tab[k].snaps == 0 && ticks(before) >= 3;
        a.send(Detach{.tab = TabId{k}});
        (void)until({&a}, [&] { return a.listed(k) != nullptr && a.listed(k)->state == TabInfo::State::free; }, 3000);
        ok(a.listed(k) != nullptr && a.listed(k)->state == TabInfo::State::free, "§5.1", "`detach` leaves the tab listed, free, its program running");
        settle({&a}, 350);
        a.expect(k, have);
        a.send(Attach{.tab = TabId{k}, .cols = 80, .rows = 24, .have = have, .formats = {"vt"}});
        (void)until({&a}, [&] { return a.tab[k].snaps > 0 || ticks(before + a.tab[k].out) >= ticks(before) + 3; }, 5000);
        const long now = ticks(before + a.tab[k].out);
        ok(from0 && a.tab[k].snaps == 0 && now >= ticks(before) + 3, "§6",
           "`attach(have)` resumes: no snapshot, and `out` goes on at that very byte -- what printed while nobody showed the tab included",
           !from0 ? "the first attach did not bring the tab from its start" : a.tab[k].snaps > 0 ? "a snapshot came instead" : "the bytes do not continue the ones held");
        if (a.tab[k].took) ok(a.tab[k].took_first, "§5.2", "`took` comes first on a resume too");

        // ── §8: output is drawn for a size ──────────────────────────────────
        a.send(Detach{.tab = TabId{k}});
        (void)until({&a}, [&] { return a.listed(k) != nullptr && a.listed(k)->state == TabInfo::State::free; }, 3000);
        const std::uint64_t held = a.tab[k].at();
        Link c;
        if (greet(c)) {
            c.expect(k, kNothing);
            c.send(Attach{.tab = TabId{k}, .cols = 100, .rows = 30, .formats = {"vt"}});   // another terminal, another size
            (void)until({&a, &c}, [&] { return c.tab[k].streamed(); }, 4000);
            settle({&a, &c}, 250);
            c.send(Detach{.tab = TabId{k}});
            (void)until({&a, &c}, [&] { return a.listed(k) != nullptr && a.listed(k)->state == TabInfo::State::free; }, 3000);
            c.send(Bye{});
            a.expect(k, held);
            a.send(Attach{.tab = TabId{k}, .cols = 80, .rows = 24, .have = held, .formats = {"vt"}});
            (void)until({&a}, [&] { return a.tab[k].streamed(); }, 4000);
            settle({&a}, 250);
            const Seen& s = a.tab[k];
            if (v2) {
                ok(s.snaps > 0 && shown(s).find("tick-") != std::string::npos, "§8",
                   "a host resumes only within one size: back from a terminal of 100x30, an `attach(have)` at 80x24 is answered with a snapshot, not the bytes since",
                   s.snaps == 0 ? "it resumed by offset: bytes drawn for 100x30 were sent to a screen of 80x24" : "the snapshot does not hold the tab's output");
                sized_for(s, 80, 24, "...and the snapshot says the size it is made for");
                if (a.error(k, code::inexact) != nullptr)
                    note("§8", "...and that it may not be exact (`error` 8): this host keeps no screen of its own, and no terminal gave it one since the size changed");
            } else {
                note("§8", s.snaps == 0 ? "version 1: the host resumed across a change of size (a version 2 terminal asks for a snapshot itself, §8 rule 4)"
                                        : "version 1, yet the host sent a snapshot across a change of size");
            }
        }
        a.send(End{.tab = TabId{k}, .how = End::How::kill});
        ok(until({&a}, [&] { return a.tab[k].ended.has_value() || a.listed(k) == nullptr; }, 4000), "§5.1", "`end` (kill) ends the tab: `ended`, and it leaves the list");
    }

    // ── §8.1: size marks, for a terminal that asks ──────────────────────────
    {
        Link m, other;
        const std::uint64_t z = greet(m, {"sized"}) ? open_tab(m, 5, kSizes) : 0;
        if (z != 0) {
            m.expect(z, kNothing);
            m.send(Attach{.tab = TabId{z}, .cols = 80, .rows = 24, .formats = {"vt"}});
            (void)until({&m}, [&] { return m.tab[z].out.find("\r\nn3 ") != std::string::npos; }, 5000);
            if (m.tab[z].marks.empty()) {
                note("§8.1", "the host sends no size marks to a terminal that lists `sized` (optional)");
            } else {
                const Seen::Mark first = m.tab[z].marks.front();
                ok(first.at == m.tab[z].base && first.cols == 80 && first.rows == 24, "§8.1",
                   "to a terminal that lists `sized`, a tab's stream starts with a mark: the size it begins at");
                m.send(Size{.tab = TabId{z}, .cols = 100, .rows = 30});
                const bool answered = until({&m}, [&] { return m.tab[z].marks.back().cols == 100 && m.tab[z].marks.back().rows == 30; }, 3000);
                settle({&m}, 400);
                const auto [lines, wrong] = under_marks(m.tab[z]);
                ok(answered && lines >= 6 && wrong <= 1, "§8.1",
                   "a `size` is answered by a mark where it takes effect: every line the program prints says the size of the mark it arrives under",
                   std::to_string(wrong) + " of " + std::to_string(lines) + " lines under the wrong mark");
                // another terminal, another size, and back: a resume across both changes
                m.send(Detach{.tab = TabId{z}});
                const std::uint64_t held = m.tab[z].at();
                if (greet(other)) {
                    other.expect(z, kNothing);
                    other.send(Attach{.tab = TabId{z}, .cols = 90, .rows = 20, .formats = {"vt"}});
                    (void)until({&m, &other}, [&] { return other.tab[z].streamed(); }, 4000);
                    settle({&m, &other}, 300);
                    other.send(Detach{.tab = TabId{z}});
                    other.send(Bye{});
                    settle({&m, &other}, 100);
                    m.expect(z, held);
                    m.send(Attach{.tab = TabId{z}, .cols = 100, .rows = 30, .have = held, .formats = {"vt"}});
                    (void)until({&m}, [&] { return m.tab[z].snaps > 0 || (m.tab[z].marks.size() >= 3 && m.tab[z].marks.back().cols == 100); }, 4000);
                    settle({&m}, 400);
                    const Seen& s = m.tab[z];
                    if (s.snaps > 0) {
                        note("§8.1", "back from a terminal of another size, the host sent a snapshot rather than resume across marks (it may)");
                    } else {
                        const auto [n, bad] = under_marks(s);
                        const bool there = std::ranges::any_of(s.marks, [](const Seen::Mark& x) { return x.cols == 90 && x.rows == 20; });
                        ok(there && s.marks.back().cols == 100 && s.marks.back().rows == 30 && n >= 6 && bad <= 2, "§8.1",
                           "with marks a host resumes across changes of size: 100x30, the other terminal's 90x20, 100x30 again -- each line under the mark of the size it was drawn for",
                           std::to_string(bad) + " of " + std::to_string(n) + " lines under the wrong mark, " + std::to_string(s.marks.size()) + " marks");
                    }
                }
            }
            m.send(End{.tab = TabId{z}, .how = End::How::kill});
            (void)until({&m}, [&] { return m.tab[z].ended.has_value() || m.listed(z) == nullptr; }, 4000);
        }
    }

    // ── §7: flow ────────────────────────────────────────────────────────────
    const std::uint64_t f = open_tab(a, 3, kFlood);
    if (f != 0) {
        a.expect(f, kNothing);
        a.send(Attach{.tab = TabId{f}, .cols = 80, .rows = 24, .formats = {"vt"}});
        settle({&a}, 1200);   // never acked
        const std::size_t unacked = a.tab[f].out_total;
        ok(unacked > 0 && unacked <= kWindow, "§7", "no more than `window` bytes of `out` are sent ahead of the terminal's `ack` (a flood, window=262144, nothing acked)",
           std::to_string(unacked) + " bytes sent unacknowledged");
        const std::size_t before = a.tab[f].out_total;
        a.send(Ack{.tab = TabId{f}, .upto = a.tab[f].at()});
        ok(until({&a}, [&] { return a.tab[f].out_total > before || a.tab[f].snaps > 0; }, 3000), "§7", "an `ack` opens the window again: more output (or a snapshot that skips ahead) follows");
        if (a.tab[f].snaps > 0) note("§7", "the host skipped ahead with a snapshot rather than hold the program back");
        a.send(End{.tab = TabId{f}, .how = End::How::kill});
        (void)until({&a}, [&] { return a.tab[f].ended.has_value() || a.listed(f) == nullptr; }, 4000);
    }

    // ── level 3: checkpoints ────────────────────────────────────────────────
    if (cap("checkpoint")) {
        a.send(Checkpoint{.tab = TabId{t}, .at = a.tab[t].at(), .format = "vt", .data = {"\x1b[2J\x1b[Hthp-check was here\r\n"}});
        a.send(In{.tab = TabId{t}, .data = {"kept\n"}});
        ok(until({&a}, [&] { return has(a.tab[t], "got:kept"); }, 3000) && !a.eof, "§6", "a `checkpoint` is taken: the link lives and the tab goes on");
    } else {
        note("§6", "the host does not list `checkpoint`: it keeps screens itself, or keeps output from 0 (level 3)");
    }

    // ── §12.1: a host nobody can take down ──────────────────────────────────
    {
        Link junk;
        (void)junk.start();
        junk.raw(std::string_view{"\x03\x00\x00\x00not-thp-at-all", 18});
        const bool dropped = until({&junk, &a}, [&] { return junk.eof; }, 7000);
        a.send(Size{.tab = TabId{t}, .cols = 65535, .rows = 65535});
        a.send(Size{.tab = TabId{t}, .cols = 80, .rows = 24});
        a.send(In{.tab = TabId{t}, .data = {"alive\n"}});
        const bool alive = until({&a}, [&] { return has(a.tab[t], "got:alive"); }, 3000);
        if (dropped && alive) ok(true, "§12.1", "a link that is not THP is closed, a 65535x65535 size allocates nothing, and the other links never notice");
        else if (alive) note("§12.1", "a link that sent garbage was not closed within 7 s (the others are unharmed)");
        else ok(false, "§12.1", "the host survives a link that sends garbage and a 65535x65535 size", "the tab stopped answering");
    }

    // ── a tab's end ─────────────────────────────────────────────────────────
    a.send(In{.tab = TabId{t}, .data = {"bye\n"}});
    const bool over = until({&a}, [&] { return a.tab[t].ended.has_value(); }, 4000);
    ok(over && *a.tab[t].ended == 7, "§5", "a program that exits is told with `ended` and its exit status (7)", over ? "code " + std::to_string(*a.tab[t].ended) : "no `ended`");
    ok(until({&a}, [&] { return a.listed(t) == nullptr || a.listed(t)->state == TabInfo::State::ended; }, 3000), "§5.1", "...and its tab is gone from the list");
    const std::uint64_t unshown = open_tab(a, 4, kEcho);
    if (unshown != 0) {
        (void)until({&a}, [&] { return a.listed(unshown) != nullptr; }, 3000);
        a.send(End{.tab = TabId{unshown}});
        ok(until({&a}, [&] { return a.listed(unshown) == nullptr || a.listed(unshown)->state == TabInfo::State::ended; }, 5000), "§5.1", "`end` ends a tab no link shows");
    }
    a.send(Bye{});
    if (!until({&a}, [&] { return a.eof; }, 3000)) note("§5", "the host's command did not exit after `bye`");

    for (const char* c : {"restore", "relay", "channels", "layout"})
        if (cap(c)) note("caps", std::string{"lists `"} + c + "`: not checked here");
    return failed == 0 ? 0 : 1;
}

}  // namespace

int check_terminal(int argc, char** argv);   // thp_check_terminal.cpp

int main(int argc, char** argv) {
    ::signal(SIGPIPE, SIG_IGN);
    if (argc > 1 && std::string_view{argv[1]} == "--terminal") return check_terminal(argc - 2, argv + 2);
    int i = 1;
    for (; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-v") verbose = true;
        else if (arg == "--") { ++i; break; }
        else break;
    }
    for (; i < argc; ++i) host_argv.emplace_back(argv[i]);
    if (host_argv.empty()) {
        std::fputs("usage: thp-check [-v] -- <command that speaks THP on its stdio>\n"
                   "       thp-check -- thp-host --stdio\n"
                   "       thp-check -- ssh dev thp-host --stdio\n"
                   "Checks a THP host against docs/THP.md. -v: the command's stderr is shown.\n"
                   "THP_CHECK_PATIENCE=n waits n times longer for every answer (a slow machine, a far host).\n"
                   "       thp-check --terminal [--report PATH]\n"
                   "Checks a terminal instead: be the host it reaches (its stdin and stdout are the link).\n",
                   stderr);
        return 2;
    }
    if (const char* p = std::getenv("THP_CHECK_PATIENCE"); p != nullptr) patience = std::clamp(std::atoi(p), 1, 60);
    std::printf("thp-check: THP draft 3 (protocol version %d), host `%s`\n", static_cast<int>(kVersion), host_argv.front().c_str());
    const int rc = run();
    std::printf("%s: %d held, %d failed, %d notes\n", failed == 0 && rc == 0 ? "PASS" : "FAIL", passed, failed, noted);
    return rc;
}
