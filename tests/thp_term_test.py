#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""tools/thp_term.py, a terminal written from the spec, in a pty of its own:

1. against thp-host: a shell runs in a tab, the terminal detaches, a second
   one finds the tab with its screen, the link is cut under it and it carries
   on, the program ends;
2. against `thp-check --terminal`: the checker's own verdict on it.

    thp_term_test.py THP_TERM.PY THP_HOST THP_CHECK SCRATCH_DIR
    thp_term_test.py THP_TERM.PY - - SCRATCH_DIR -- COMMAND...   # 1 alone, against that host
"""
import os
import pty
import select
import signal
import subprocess
import sys
import time

TERM_PY = HOST = CHECK = SCRATCH = None  # (set below, or by whoever imports this)
bad = 0


def ok(held, what, detail=""):
    global bad
    bad += 0 if held else 1
    print(("  ok    " if held else "  FAIL  ") + what)
    if not held and detail:
        print("    (" + detail[-600:].replace("\x1b", "^[") + ")")


class Run:
    """thp_term.py in a pty, as a person at a terminal would have it."""

    def __init__(self, script, *argv):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execvp(sys.executable, [sys.executable, script, *argv])
        self.seen = b""
        self.code = None

    def read(self, seconds=0.1):
        if select.select([self.fd], [], [], seconds)[0]:
            try:
                self.seen += os.read(self.fd, 1 << 16)
            except OSError:
                pass

    def until(self, what, seconds=20):
        """True once `what` (bytes, or a function) holds."""
        by = time.monotonic() + seconds
        done = (lambda: what in self.seen) if isinstance(what, bytes) else what
        while not done():
            if time.monotonic() > by:
                return False
            self.read()
        return True

    def type(self, keys):
        os.write(self.fd, keys)

    def exited(self, seconds=10):
        def gone():
            if self.code is None:
                pid, status = os.waitpid(self.pid, os.WNOHANG)
                if pid:
                    self.code = os.waitstatus_to_exitcode(status)
            return self.code is not None
        return self.until(gone, seconds)

    def kill(self):
        if self.code is None:
            os.kill(self.pid, signal.SIGKILL)
            os.waitpid(self.pid, 0)
            self.code = -9


def bridges(pid):
    out = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True, text=True).stdout
    return [int(p) for p in out.split()]


def against_host():
    sock = os.path.join(SCRATCH, "host", "sock")
    if os.path.exists(sock):
        os.remove(sock)
    daemon = subprocess.Popen([HOST, "--socket", sock])
    by = time.monotonic() + 10
    while not os.path.exists(sock) and time.monotonic() < by:
        select.select([], [], [], 0.02)
    try:  # (the host is this test's own, so it ends with it whatever happens)
        with_host([HOST, "--stdio", "--socket", sock])
    finally:
        daemon.kill()
        daemon.wait()


def with_host(command):
    host = ["--run", "/bin/sh", "--", *command]  # (/bin/sh, whatever the user's shell is)
    a = Run(TERM_PY, *host)
    try:
        a.until(lambda: len(a.seen) > 0, 10)  # the shell's prompt, or anything at all
        a.type(b"echo got-$((6*7))\r")
        ok(a.until(b"got-42"), "a shell in a tab the host opened: typed, and its answer drawn", a.seen.decode(errors="replace"))
        a.type(b"\x1c")
        ok(a.exited() and a.code == 0 and b"detached" in a.seen, "ctrl+\\ detaches and leaves", "exit %s" % a.code)
    finally:
        a.kill()
    b = Run(TERM_PY, *host)
    try:
        ok(b.until(b"got-42"), "a second terminal finds the tab no terminal has, with what it printed", b.seen.decode(errors="replace"))
        # the link is cut under it: the same screen, and output goes on at the byte it had
        kids = bridges(b.pid)
        for k in kids:
            os.kill(k, signal.SIGKILL)
        ok(len(kids) == 1 and b.until(b"the link dropped"), "its link is cut: it says so and tries again")
        mark = len(b.seen)
        back = False  # (keys typed before its attach on the new link go nowhere: typed until one lands)
        for _ in range(40):
            b.type(b"echo back-$((40+2))\r")
            back = b.until(lambda: b"back-42" in b.seen[mark:], 0.5)
            if back:
                break
        ok(back, "...and is back in the same tab", b.seen[mark:].decode(errors="replace"))
        ok(b"\x1b[2J" not in b.seen[mark:] and b"got-42" not in b.seen[mark:],
           "...resumed, not repainted: nothing it already had was sent again (attach.have)", b.seen[mark:].decode(errors="replace"))
        b.type(b"exit\r")
        ok(b.until(b"ended: 0") and b.exited() and b.code == 0, "the program ends: the terminal is told its exit code and leaves", "exit %s" % b.code)
    finally:
        b.kill()


# thp_term.py with one rule broken: the checker must say which
BROKEN = {
    "takes a tab back by itself": ("sent `error` 5", """
on = thp_term.Term.on
def grab(self, link, name, tab, f):
    on(self, link, name, tab, f)
    if name == "error" and f[0] == 5:
        self.attach(link)
thp_term.Term.on = grab
"""),
    "forgets its offset when the link drops": ("after the link dropped", """
attach = thp_term.Term.attach
def fresh(self, link):
    self.at = thp_term.NOTHING
    attach(self, link)
thp_term.Term.attach = fresh
"""),
}


def checked(script, report, host=None, pre=()):
    """What `thp-check --terminal` says of the terminal `script`, used as a person would.

    `host`: the command the terminal reaches instead of the checker itself -- a relay
    that reaches it, which is then the terminal checked."""
    for f in (report, report + ".state", report + ".stream"):
        if os.path.exists(f):
            os.remove(f)
    said = lambda text: os.path.exists(report) and text in open(report).read()
    t = Run(script, *pre, "--", *(host or [CHECK, "--terminal", "--report", report]))
    try:
        shown = t.until(b"type  ", 60)
        t.type(b"thp")
        dropped = t.until(b"the link drops now", 30)
        # taken from it: once the checker has seen it wait, the user's word
        t.until(lambda: said("sent `error` 5"), 60)
        t.type(b"\r")
        t.until(lambda: said("PASS:") or said("FAIL:"), 60)
        t.exited(10)
        return shown, dropped, open(report).read() if os.path.exists(report) else ""
    finally:
        t.kill()


def against_checker():
    shown, dropped, text = checked(TERM_PY, os.path.join(SCRATCH, "terminal.txt"))
    ok(shown, "thp-check --terminal: its tab is shown, and asks for a word")
    ok(dropped, "...it drops the link half way, on purpose")
    ok(text.rstrip().split("\n")[-1].startswith("PASS") and "FAIL" not in text, "...and its verdict on thp_term.py is PASS", text)
    print("".join("    | " + l + "\n" for l in text.rstrip().split("\n")), end="")
    for n, (what, (line, patch)) in enumerate(BROKEN.items()):
        script = os.path.join(SCRATCH, "broken%d.py" % n)
        with open(script, "w") as f:
            f.write("import sys\nsys.path.insert(0, %r)\nimport thp_term\n%s\nsys.exit(thp_term.main())\n" % (os.path.dirname(TERM_PY), patch))
        _, _, text = checked(script, os.path.join(SCRATCH, "broken%d.txt" % n))
        fails = [l for l in text.split("\n") if l.startswith("  FAIL")]
        ok(len(fails) == 1 and line in fails[0] and text.rstrip().split("\n")[-1].startswith("FAIL"),
           "...a terminal that " + what + " fails, on that line alone", text)


if __name__ == "__main__":
    TERM_PY, HOST, CHECK, SCRATCH = sys.argv[1:5]
    os.makedirs(SCRATCH, exist_ok=True)
    if len(sys.argv) > 6 and sys.argv[5] == "--":
        with_host(sys.argv[6:])
    else:
        against_host()
        against_checker()
    print("PASS" if bad == 0 else "FAIL: %d" % bad)
    sys.exit(1 if bad else 0)
