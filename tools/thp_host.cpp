// SPDX-License-Identifier: MIT
//
// thp-host -- a whole THP host (docs/THP.md), small enough to read.
//
//     thp-host [--socket PATH]            keep tabs; serve links on a unix socket
//     thp-host --stdio [--socket PATH]    one link on stdin/stdout (ssh dev thp-host --stdio);
//                                         starts the host if it is not running
//
// It has NO terminal emulator: a tab is a pty, the output it kept, and where in
// that output the tab's size changed. Screens come from the terminals that show
// the tabs (`checkpoint`, §6). That is levels 1-4 of §12 and most of 5 (`ping`,
// `took`; not `restore`), with size marks (§8.1) -- everything a terminal needs
// a host for, in one file. It is the other end to write a terminal against, and
// thp-check holds it to the spec like any other host.
//
// What it leaves out, on purpose: surviving a reboot (§6.1), relays (§11),
// channels (§13), handoff (§2.3), Windows. See `hand keep` for those.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "toe/thp/thp.hpp"

namespace {

using namespace toe::thp;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kKeep = 4u << 20;      ///< output kept per tab
constexpr std::size_t kChunk = 64u << 10;    ///< one `out` frame at most
constexpr std::size_t kMaxInput = 1u << 20;  ///< keys queued for a program that is not reading
constexpr std::size_t kMaxMarks = 64;

/// From offset `at` on, the tab was `cols` x `rows` (§8: output is drawn for a size).
struct Mark {
    std::uint64_t at = 0;
    std::uint16_t cols = 80, rows = 24;
};

struct Tab {
    std::uint64_t id = 0;
    int pty = -1;
    pid_t pid = -1;
    bool alive = true;
    std::int32_t code = -1;
    Clock::time_point hung{};        ///< `end` 0 was asked then: killed if it lingers
    std::uint16_t cols = 80, rows = 24;
    std::string program, cwd;
    // output: `kept` holds offsets [base, base + kept.size())
    std::string kept;
    std::uint64_t base = 0;
    std::vector<Mark> marks{Mark{}};  ///< every size within what is kept; the first is the size at `base`
    bool inexact = false;             ///< output left that no checkpoint covers (§6), or a mark was lost
    struct {
        bool has = false;
        std::uint64_t at = 0;
        std::string format, data;
        std::uint16_t cols = 0, rows = 0;
    } cp;                             ///< the newest screen a terminal gave (§6)
    // input (§5.2)
    std::string inq;
    std::uint64_t took = 0;
    // the one link that shows it (§8), and how far that link is
    int shown = -1;
    std::uint64_t sent = 0, acked = 0, marked = 0;
    int ephemeral_of = -1;

    [[nodiscard]] std::uint64_t end() const { return base + kept.size(); }
    [[nodiscard]] const Mark& size_at(std::uint64_t at) const {
        const Mark* m = &marks.front();
        for (const Mark& x : marks)
            if (x.at <= at) m = &x;
        return *m;
    }
};

struct Link {
    int id = 0;
    int fd = -1;
    Decoder<Up> in;
    std::string out;
    bool greeted = false, bye = false, dead = false;
    bool marks = false;               ///< it lists `sized` (§8.1)
    std::uint64_t window = 1u << 20;  ///< §7
    Clock::time_point born = Clock::now();
    template <Message M> void send(const M& m) { encode_into(out, m); }
};

struct Host {
    int listener = -1;
    std::string instance;
    std::vector<Link> links;
    std::vector<Tab> tabs;
    std::map<std::string, std::string> layouts;
    std::uint64_t next_tab = 1;
    int next_link = 1;
    Clock::time_point idle_since = Clock::now();

    Tab* tab(TabId id) {
        for (Tab& t : tabs)
            if (t.id == static_cast<std::uint64_t>(id)) return &t;
        return nullptr;
    }
    Link* link(int id) {
        for (Link& l : links)
            if (l.id == id && !l.dead) return &l;
        return nullptr;
    }

    // ── the list (§4.1: whole, on every change) ─────────────────────────────
    void announce() {
        Tabs now;
        for (const Tab& t : tabs)
            now.list.push_back(TabInfo{.id = t.id, .title = t.program, .cwd = t.cwd, .program = t.program, .cols = t.cols, .rows = t.rows,
                                       .state = !t.alive ? TabInfo::State::ended : t.shown >= 0 ? TabInfo::State::shown : TabInfo::State::free,
                                       .at = t.end()});
        for (Link& l : links)
            if (l.greeted && !l.dead) l.send(now);
    }

    // ── output ──────────────────────────────────────────────────────────────
    /// Read what the pty holds into `kept`. False: the program is gone.
    bool read_pty(Tab& t) {
        char buf[65536];
        for (int i = 0; i < 16 && t.kept.size() < kKeep + sizeof buf; ++i) {
            const ssize_t n = ::read(t.pty, buf, sizeof buf);
            if (n > 0) {
                t.kept.append(buf, static_cast<std::size_t>(n));
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
            return false;   // EOF, or EIO: every writer closed it
        }
        trim(t);
        return true;
    }
    /// Make room. Never what the showing link has not been sent (the pty waits instead: the
    /// throttle a terminal always was, §12.1); what leaves uncovered by a checkpoint is said (§6).
    void trim(Tab& t) {
        if (t.kept.size() <= kKeep) return;
        const std::uint64_t limit = t.shown >= 0 ? t.sent : t.end();
        const std::uint64_t drop = std::min<std::uint64_t>(t.kept.size() - kKeep / 2, limit - t.base);
        if (drop == 0) return;
        if (!(t.cp.has && t.cp.at >= t.base + drop)) t.inexact = true;
        t.kept.erase(0, static_cast<std::size_t>(drop));
        t.base += drop;
        while (t.marks.size() > 1 && t.marks[1].at <= t.base) t.marks.erase(t.marks.begin());
        t.marks.front().at = std::min(t.marks.front().at, t.base);
    }
    /// Send the showing link what its window allows, with a mark where each size begins (§7, §8.1).
    void pump(Tab& t) {
        Link* l = link(t.shown);
        if (l == nullptr) return;
        for (;;) {
            if (l->marks)
                for (const Mark& m : t.marks)
                    if (m.at > t.marked && m.at <= t.sent) {
                        l->send(Sized{.tab = TabId{t.id}, .cols = m.cols, .rows = m.rows});
                        t.marked = m.at;
                    }
            std::uint64_t n = std::min<std::uint64_t>({kChunk, t.end() - t.sent, l->window - std::min(l->window, t.sent - t.acked)});
            for (const Mark& m : t.marks)
                if (m.at > t.sent) n = std::min(n, m.at - t.sent);   // a frame ends where a size does
            if (n == 0 || l->out.size() > (8u << 20)) break;
            l->send(Out{.tab = TabId{t.id}, .data = {t.kept.substr(static_cast<std::size_t>(t.sent - t.base), static_cast<std::size_t>(n))}});
            t.sent += n;
        }
    }

    // ── size (§8) ───────────────────────────────────────────────────────────
    void resize(Tab& t, std::uint16_t cols, std::uint16_t rows, std::uint16_t px_w = 0, std::uint16_t px_h = 0) {
        cols = std::clamp<std::uint16_t>(cols, 2, 1000);   // §12.1: trust no size
        rows = std::clamp<std::uint16_t>(rows, 1, 500);
        const bool grid = cols != t.cols || rows != t.rows;
        if (t.alive) {
            if (grid) (void)read_pty(t);   // what it wrote until now was drawn for the old size
            const winsize ws{rows, cols, px_w, px_h};
            (void)::ioctl(t.pty, TIOCSWINSZ, &ws);
        }
        if (!grid) return;
        t.cols = cols;
        t.rows = rows;
        if (t.marks.back().at == t.end()) t.marks.back() = Mark{t.end(), cols, rows};   // nothing was drawn at the size before
        else t.marks.push_back(Mark{t.end(), cols, rows});
        if (t.marks.size() > kMaxMarks) {   // one too many to keep: the oldest stretch is read at its neighbour's size
            t.marks.erase(t.marks.begin() + 1);
            t.inexact = true;
        }
    }

    // ── the messages ────────────────────────────────────────────────────────
    void on(Link& l, const Hello& h) {
        if (const auto w = h.cap("window")) l.window = std::max<std::uint64_t>(std::strtoull(std::string{*w}.c_str(), nullptr, 10), 4096);
        l.marks = h.cap("sized").has_value();
        if (l.greeted) return;
        l.greeted = true;
        char name[256] = "";
        (void)::gethostname(name, sizeof name - 1);
        l.send(Hello{.who = "thp-host 0.1", .place = name, .caps = {"snap=vt", "checkpoint", "layout", "ping", "max=" + std::to_string(kMaxFrame), "instance=" + instance}});
        if (const auto it = layouts.find(h.who); it != layouts.end()) l.send(Layout{.who = h.who, .data = {it->second}});
        announce();
    }
    void on(Link& l, const Open& o) {
        if (!o.place.empty()) {   // (not a relay: §11)
            l.send(Opened{.req = o.req, .error = "this host reaches no other place"});
            return;
        }
        Tab t;
        t.cols = std::clamp<std::uint16_t>(o.cols, 2, 1000);
        t.rows = std::clamp<std::uint16_t>(o.rows, 1, 500);
        t.marks = {Mark{0, t.cols, t.rows}};
        const winsize ws{t.rows, t.cols, 0, 0};
        t.pid = ::forkpty(&t.pty, nullptr, nullptr, &ws);
        if (t.pid < 0) {
            l.send(Opened{.req = o.req, .error = std::string{"no pty: "} + std::strerror(errno)});
            return;
        }
        if (t.pid == 0) {
            if (!o.cwd.empty()) (void)::chdir(o.cwd.c_str());
            ::setenv("TERM", "xterm-256color", 0);
            for (const auto& [k, v] : o.env) ::setenv(k.c_str(), v.c_str(), 1);
            std::vector<std::string> argv = o.argv;
            if (argv.empty()) argv.emplace_back(std::getenv("SHELL") != nullptr ? std::getenv("SHELL") : "/bin/sh");
            std::vector<char*> av;
            for (std::string& s : argv) av.push_back(s.data());
            av.push_back(nullptr);
            ::execvp(av[0], av.data());
            std::fprintf(stderr, "%s: %s\r\n", av[0], std::strerror(errno));
            ::_exit(127);
        }
        (void)::fcntl(t.pty, F_SETFL, ::fcntl(t.pty, F_GETFL) | O_NONBLOCK);
        (void)::fcntl(t.pty, F_SETFD, FD_CLOEXEC);
        t.id = next_tab++;
        const std::string& exe = o.argv.empty() ? std::string{"shell"} : o.argv.front();
        t.program = exe.substr(exe.find_last_of('/') == std::string::npos ? 0 : exe.find_last_of('/') + 1);
        t.cwd = o.cwd;
        if (o.flags & Open::kEphemeral) t.ephemeral_of = l.id;
        l.send(Opened{.tab = TabId{t.id}, .req = o.req});
        tabs.push_back(std::move(t));
        announce();
    }
    void on(Link& l, const Attach& a) {
        Tab* t = tab(a.tab);
        if (t == nullptr) {
            l.send(Error{.tab = a.tab, .code = code::no_tab, .text = "no such tab"});
            return;
        }
        // §8: one terminal per tab -- the one that had it is told
        if (Link* was = link(t->shown); was != nullptr && was != &l) was->send(Error{.tab = a.tab, .code = code::taken, .text = "taken by another terminal"});
        t->shown = l.id;
        if (a.cols > 0 && a.rows > 0) resize(*t, a.cols, a.rows);
        l.send(Took{.tab = a.tab, .upto = t->took});   // §5.2: before anything else of the tab's
        const std::uint64_t sized_at = t->marks.back().at;
        const bool reads_cp = t->cp.has && t->cp.at >= t->base && (t->cp.format == "vt" || std::ranges::find(a.formats, t->cp.format) != a.formats.end());
        if (a.have != kNothing && a.have >= t->base && a.have <= t->end() && (l.marks || a.have >= sized_at)) {
            t->sent = a.have;   // §6: resume, within one size (or across marked ones)
        } else if (reads_cp) {
            // the newest screen a terminal gave, as it gave it, and the bytes after it. Bytes from
            // before a later change of size are exact only to a terminal that keeps to marks.
            if (!l.marks && t->cp.at < sized_at) l.send(Error{.tab = a.tab, .code = code::inexact, .text = "its size changed since its screen was last kept"});
            l.send(Snapshot{.tab = a.tab, .at = t->cp.at, .format = t->cp.format, .cols = t->cp.cols, .rows = t->cp.rows, .data = {t->cp.data}});
            t->sent = t->cp.at;
        } else if (t->base == 0 && !t->inexact && (l.marks || sized_at == 0)) {
            t->sent = 0;   // all of it is here, drawn for this size: `out` from 0 is the tab
        } else {
            // no screen was ever kept: the bytes this host still holds, from an empty screen (§6)
            l.send(Error{.tab = a.tab, .code = code::inexact, .text = t->inexact ? "some of its output was dropped" : "its size changed and no terminal kept its screen"});
            const Mark& m = t->size_at(t->base);
            l.send(Snapshot{.tab = a.tab, .at = t->base, .format = "vt", .cols = m.cols, .rows = m.rows, .data = {}});
            t->sent = t->base;
        }
        t->acked = t->sent;
        if (l.marks) {   // §8.1: the size the stream starts at
            const Mark& m = t->size_at(t->sent);
            l.send(Sized{.tab = a.tab, .cols = m.cols, .rows = m.rows});
            t->marked = m.at;
        }
        pump(*t);
        announce();
    }
    void on(Link& l, const In& i) {
        Tab* t = tab(i.tab);
        if (t == nullptr || t->shown != l.id || !t->alive) return;   // §8: only the link that shows a tab types into it
        if (t->inq.size() + i.data.data.size() > kMaxInput) return;   // (not taken: `took` does not count it)
        t->inq += i.data.data;
        t->took += i.data.data.size();
        feed(*t);
    }
    void feed(Tab& t) {
        while (!t.inq.empty()) {
            const ssize_t n = ::write(t.pty, t.inq.data(), t.inq.size());
            if (n <= 0) return;   // the tty takes it when the program reads (§12.1: never block on a program)
            t.inq.erase(0, static_cast<std::size_t>(n));
        }
    }
    void on(Link& l, const Size& s) {
        if (Tab* t = tab(s.tab); t != nullptr && t->shown == l.id && s.cols > 0 && s.rows > 0) {
            const bool grid = s.cols != t->cols || s.rows != t->rows;
            resize(*t, s.cols, s.rows, s.px_w, s.px_h);
            pump(*t);   // (the mark that answers it)
            if (grid) announce();
        }
    }
    void on(Link& l, const Ack& a) {
        if (Tab* t = tab(a.tab); t != nullptr && t->shown == l.id) {
            t->acked = std::clamp(a.upto, t->acked, t->sent);
            pump(*t);
        }
    }
    void on(Link& l, const Checkpoint& c) {
        Tab* t = tab(c.tab);
        if (t == nullptr || t->shown != l.id || c.at < t->base || c.at > t->end() || (t->cp.has && c.at < t->cp.at)) return;
        const Mark& m = t->size_at(c.at);
        t->cp = {true, c.at, c.format, c.data.data, m.cols, m.rows};
        t->inexact = false;   // a screen covers everything before it
    }
    void on(Link& l, const Detach& d) {
        if (Tab* t = tab(d.tab); t != nullptr && t->shown == l.id) {
            t->shown = -1;
            announce();
        }
    }
    void on(Link&, const End& e) {
        Tab* t = tab(e.tab);
        if (t == nullptr || !t->alive) return;
        (void)::kill(-t->pid, e.how == End::How::kill ? SIGKILL : SIGHUP);
        t->hung = Clock::now();
    }
    void on(Link&, const Layout& lay) {
        if (lay.data.data.size() <= (256u << 10) && (layouts.contains(lay.who) || layouts.size() < 64)) layouts[lay.who.substr(0, 256)] = lay.data.data;
    }
    void on(Link& l, const Claim& c) {
        if (Tab* t = tab(c.tab); t != nullptr && t->ephemeral_of == l.id) t->ephemeral_of = -1;
    }
    void on(Link& l, const Ping& p) { l.send(Pong{.id = p.id}); }
    void on(Link& l, const Bye&) { l.bye = true; }
    void on(Link&, const Pong&) {}
    void on(Link&, const Error&) {}
    void on(Link& l, const Listen& x) { l.send(Listening{.lid = x.lid, .error = "this host serves no channels"}); }
    void on(Link& l, const Connect& x) { l.send(Connected{.chan = x.chan, .error = "this host serves no channels"}); }
    void on(Link&, const Connected&) {}
    void on(Link&, const Data&) {}
    void on(Link&, const Credit&) {}
    void on(Link&, const Shut&) {}

    // ── a link's end, a program's end ───────────────────────────────────────
    /// §5.1: detaches its tabs, ends none -- but the ones opened to end with it.
    void drop(Link& l) {
        l.dead = true;
        for (Tab& t : tabs) {
            if (t.shown == l.id) t.shown = -1;
            if (t.ephemeral_of == l.id && t.alive) (void)::kill(-t.pid, SIGHUP);
        }
    }
    void reap(Tab& t) {
        int status = 0;
        if (::waitpid(t.pid, &status, WNOHANG) != t.pid) return;
        (void)read_pty(t);   // its last words
        t.alive = false;
        t.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }

    int run() {
        for (;;) {
            // what to wait for
            std::vector<pollfd> fds{{listener, POLLIN, 0}};
            for (Link& l : links) fds.push_back({l.fd, static_cast<short>(POLLIN | (l.out.empty() ? 0 : POLLOUT)), 0});
            const std::size_t first_tab = fds.size();
            for (Tab& t : tabs)
                fds.push_back({t.alive ? t.pty : -1, static_cast<short>((t.kept.size() < kKeep ? POLLIN : 0) | (t.inq.empty() ? 0 : POLLOUT)), 0});
            (void)::poll(fds.data(), fds.size(), 200);
            const auto now = Clock::now();
            // links: read, dispatch, write
            for (std::size_t i = 0; i < links.size(); ++i) {
                Link& l = links[i];
                if (fds[1 + i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    char buf[65536];
                    const ssize_t n = ::read(l.fd, buf, sizeof buf);
                    if (n > 0) l.in.feed(std::string_view{buf, static_cast<std::size_t>(n)});
                    else if (n == 0 || (errno != EAGAIN && errno != EINTR)) drop(l);
                    while (!l.dead && !l.bye) {
                        auto m = l.in.next();
                        if (!m) break;
                        if (!l.greeted && !std::holds_alternative<Hello>(*m)) {   // §4.1: nothing may come before hello
                            drop(l);
                            break;
                        }
                        std::visit([&](const auto& x) { on(l, x); }, *m);
                    }
                    if (l.in.bad()) drop(l);   // §12.1: not THP -- this link, and no other
                }
                if (!l.greeted && now - l.born > std::chrono::seconds(5)) drop(l);
            }
            // tabs: read, feed, send, end
            for (std::size_t i = 0; i < tabs.size() && first_tab + i < fds.size(); ++i) {
                Tab& t = tabs[i];
                if (t.alive && (fds[first_tab + i].revents & (POLLIN | POLLHUP | POLLERR))) (void)read_pty(t);
                if (t.alive && (fds[first_tab + i].revents & POLLOUT)) feed(t);
                if (t.alive) reap(t);
                if (t.alive && t.hung != Clock::time_point{} && now - t.hung > std::chrono::seconds(2)) (void)::kill(-t.pid, SIGKILL);   // §12.1: end cleanly
                pump(t);
            }
            const std::size_t had = tabs.size();
            std::erase_if(tabs, [&](Tab& t) {
                if (t.alive) return false;
                Link* l = link(t.shown);
                if (l != nullptr && t.sent < t.end()) return false;   // it is still owed the program's last output
                if (l != nullptr) l->send(Ended{.tab = TabId{t.id}, .code = t.code});
                ::close(t.pty);
                return true;
            });
            if (tabs.size() != had) announce();
            for (Link& l : links) {
                while (!l.dead && !l.out.empty()) {
                    const ssize_t n = ::write(l.fd, l.out.data(), l.out.size());
                    if (n > 0) l.out.erase(0, static_cast<std::size_t>(n));
                    else if (errno == EAGAIN || errno == EINTR) break;
                    else drop(l);
                }
                if (l.bye && l.out.empty()) drop(l);
            }
            for (Link& l : links)
                if (l.dead) ::close(l.fd);
            if (std::erase_if(links, [](const Link& l) { return l.dead; }) > 0) announce();
            // a new link
            if (fds[0].revents & POLLIN) {
                const int fd = ::accept(listener, nullptr, nullptr);
                if (fd >= 0) {
                    (void)::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
                    (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
                    Link l;
                    l.id = next_link++;
                    l.fd = fd;
                    links.push_back(std::move(l));
                }
            }
            // nothing to keep and nobody there: done
            if (!tabs.empty() || !links.empty()) idle_since = now;
            else if (now - idle_since > std::chrono::seconds(3)) return 0;
        }
    }
};

// ── where it listens (§10: the owner alone) ─────────────────────────────────

std::string default_socket() {
    const char* run = std::getenv("XDG_RUNTIME_DIR");
    const std::string dir = run != nullptr && *run != '\0' ? std::string{run} + "/thp-host" : "/tmp/thp-host-" + std::to_string(::getuid());
    return dir + "/sock";
}
bool fill(sockaddr_un& sa, const std::string& path) {
    sa = {};
    sa.sun_family = AF_UNIX;
    if (path.size() >= sizeof sa.sun_path) return false;
    std::memcpy(sa.sun_path, path.c_str(), path.size() + 1);
    return true;
}
int connect_to(const std::string& path) {
    sockaddr_un sa;
    if (!fill(sa, path)) return -1;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && ::connect(fd, reinterpret_cast<const sockaddr*>(&sa), sizeof sa) == 0) return fd;
    if (fd >= 0) ::close(fd);
    return -1;
}
int serve(const std::string& path) {
    const std::string dir = path.substr(0, path.find_last_of('/'));
    (void)::mkdir(dir.c_str(), 0700);
    struct stat st {};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || (st.st_mode & 077) != 0) {
        std::fprintf(stderr, "thp-host: %s must be a directory of yours alone (0700)\n", dir.c_str());
        return 1;
    }
    if (const int there = connect_to(path); there >= 0) {
        ::close(there);
        std::fprintf(stderr, "thp-host: a host already serves %s\n", path.c_str());
        return 1;
    }
    (void)::unlink(path.c_str());
    sockaddr_un sa;
    Host h;
    h.listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (!fill(sa, path) || h.listener < 0 || ::bind(h.listener, reinterpret_cast<const sockaddr*>(&sa), sizeof sa) != 0 || ::listen(h.listener, 16) != 0) {
        std::fprintf(stderr, "thp-host: %s: %s\n", path.c_str(), std::strerror(errno));
        return 1;
    }
    (void)::fcntl(h.listener, F_SETFD, FD_CLOEXEC);
    char token[32];
    std::snprintf(token, sizeof token, "%lx%x", static_cast<unsigned long>(std::chrono::system_clock::now().time_since_epoch().count()), static_cast<unsigned>(::getpid()));
    h.instance = token;   // §5: tab ids and offsets mean something within this run only
    ::signal(SIGPIPE, SIG_IGN);
    const int rc = h.run();
    (void)::unlink(path.c_str());
    return rc;
}
/// One link on stdin/stdout: bytes both ways until either side ends.
int stdio(const std::string& path, const char* self) {
    int fd = connect_to(path);
    if (fd < 0) {   // no host yet: start one, of its own session, and wait for its socket
        if (::fork() == 0) {
            (void)::setsid();
            const int null = ::open("/dev/null", O_RDWR);
            for (int i = 0; i < 3; ++i) (void)::dup2(null, i);
            ::execlp(self, self, "--socket", path.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }
        for (int i = 0; i < 100 && fd < 0; ++i) {
            ::poll(nullptr, 0, 20);
            fd = connect_to(path);
        }
    }
    if (fd < 0) {
        std::fprintf(stderr, "thp-host: no host at %s, and one could not be started\n", path.c_str());
        return 1;
    }
    ::signal(SIGPIPE, SIG_IGN);
    pollfd p[2] = {{0, POLLIN, 0}, {fd, POLLIN, 0}};
    char buf[65536];
    const auto copy = [&](int from, int to) {
        const ssize_t n = ::read(from, buf, sizeof buf);
        if (n <= 0) return false;
        for (ssize_t at = 0; at < n;) {
            const ssize_t w = ::write(to, buf + at, static_cast<std::size_t>(n - at));
            if (w <= 0) return false;
            at += w;
        }
        return true;
    };
    for (;;) {
        if (::poll(p, 2, -1) < 0 && errno != EINTR) return 1;
        if ((p[0].revents & (POLLIN | POLLHUP)) && !copy(0, fd)) return 0;
        if ((p[1].revents & (POLLIN | POLLHUP)) && !copy(fd, 1)) return 0;
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string path = default_socket();
    bool bridge = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--stdio") bridge = true;
        else if (arg == "--socket" && i + 1 < argc) path = argv[++i];
        else {
            std::fputs("usage: thp-host [--stdio] [--socket PATH]\n"
                       "A THP host (docs/THP.md) with no emulator: it keeps tabs, and serves links on a unix socket.\n"
                       "  --stdio   be one link on stdin/stdout (ssh dev thp-host --stdio), starting the host if need be\n",
                       stderr);
            return 2;
        }
    }
    return bridge ? stdio(path, argv[0]) : serve(path);
}
