// SPDX-License-Identifier: LGPL-2.0-or-later
//
// toe_term — a headless terminal: run a program on a pty with toe as its
// terminal. Everything the program writes is folded into a toe Model, and
// every reply toe produces (DA, CPR, DECRQCRA, DECRQSS, colour queries...) is
// written back to it, exactly as a windowed emulator would. No pixels.
//
// It exists so interactive conformance suites that talk to "the terminal" on
// their tty (esctest2, the xterm maintainer's suite) can be pointed at toe:
//
//   toe_term [-s COLSxROWS] [-o screen.txt] -- python3 esctest.py ...
//
// The program's exit status is returned; -o writes the final screen.

#include "toe/term/update.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <poll.h>
#include <pty.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <variant>

namespace {

void put_utf8(std::string &out, char32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

void write_all(int fd, std::string_view s) {
    while (!s.empty()) {
        const ssize_t n = ::write(fd, s.data(), s.size());
        if (n > 0) {
            s.remove_prefix(static_cast<std::size_t>(n));
        } else if (n < 0 && errno != EINTR && errno != EAGAIN) {
            return;
        }
    }
}

} // namespace

int main(int argc, char **argv) {
    int cols = 80, rows = 24;
    const char *screen_out = nullptr;
    int i = 1;
    for (; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--") { ++i; break; }
        if (a == "-s" && i + 1 < argc) {
            std::sscanf(argv[++i], "%dx%d", &cols, &rows);
        } else if (a == "-o" && i + 1 < argc) {
            screen_out = argv[++i];
        } else {
            break;
        }
    }
    if (i >= argc) {
        std::fprintf(stderr, "usage: toe_term [-s COLSxROWS] [-o screen.txt] -- program [args...]\n");
        return 2;
    }

    winsize ws{};
    ws.ws_col = static_cast<unsigned short>(cols);
    ws.ws_row = static_cast<unsigned short>(rows);
    int master = -1;
    const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) { std::perror("forkpty"); return 1; }
    if (pid == 0) {
        ::setenv("TERM", "xterm", 1);
        ::execvp(argv[i], argv + i);
        std::perror("exec");
        ::_exit(127);
    }

    toe::term::Config cfg;
    if (std::getenv("TOE_TERM_XTERM_COLORS")) { // stock xterm: black on white
        cfg.default_fg = toe::rgb(0, 0, 0);
        cfg.default_bg = toe::rgb(255, 255, 255);
    }
    toe::term::Model m{cfg, toe::Extent{cols, rows}};
    m.screen.set_display_size(toe::Extent{160, 50}); // a pretend monitor, in cells
    char buf[65536];
    for (;;) {
        pollfd p{master, POLLIN, 0};
        const int r = ::poll(&p, 1, 1000);
        if (r < 0 && errno == EINTR) continue;
        if (r == 0) {
            if (::waitpid(pid, nullptr, WNOHANG) == pid) break;
            continue;
        }
        const ssize_t n = ::read(master, buf, sizeof buf);
        if (n <= 0) break; // EIO: the program and everything it spawned exited
        for (auto &cmd : toe::term::feed_output(m, std::string_view(buf, static_cast<std::size_t>(n)))) {
            if (auto *w = std::get_if<toe::WriteChild>(&cmd)) {
                write_all(master, w->bytes);
            } else if (auto *rz = std::get_if<toe::ResizePty>(&cmd)) {
                // Do what a windowed terminal does: resize (unless the model
                // already did, for a program's own request), tell the pty.
                if (!rz->requested) toe::term::resize(m, rz->size);
                winsize nws{};
                nws.ws_col = static_cast<unsigned short>(rz->size.cols);
                nws.ws_row = static_cast<unsigned short>(rz->size.rows);
                ::ioctl(master, TIOCSWINSZ, &nws);
                rows = rz->size.rows;
            }
        }
    }

    int st = 0;
    ::waitpid(pid, &st, 0);
    if (screen_out) {
        std::ofstream f(screen_out);
        for (int r = 0; r < rows; ++r) {
            std::string line;
            for (const auto &c : m.screen.row(toe::Row{r})) {
                if (c.width == 0) continue;
                put_utf8(line, c.cp);
                for (char32_t mk : m.screen.marks_of(c)) put_utf8(line, mk);
            }
            while (!line.empty() && line.back() == ' ') line.pop_back();
            f << line << '\n';
        }
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}
