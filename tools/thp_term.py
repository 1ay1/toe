#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A THP terminal written from docs/THP.md alone: Appendix D, as a program.

It has no screen of its own -- the terminal it runs in draws. What is here is
everything else a terminal does to show a tab that a host keeps (§12 levels 1
and 2): say hello, list, open, attach, type, resize, ack, be told the tab was
taken, lose the link and carry on at the very byte it had. The codec is
tools/thp_vectors.py, written from the same document.

    python3 tools/thp_term.py -- thp-host --stdio            # this machine
    python3 tools/thp_term.py -- ssh dev thp-host --stdio    # another one
    python3 tools/thp_term.py --tab 3 -- ssh dev hand keep --stdio

With no --tab it shows the first tab no terminal has, or opens one (--new:
always; --run WORD, once per word: its program, the host's shell if none).
ctrl+\\ detaches: the tab runs on, and the same command has it back.
"""
import fcntl
import os
import select
import struct
import subprocess
import sys
import termios
import time
import tty

from thp_vectors import BODY, Reader, encode

NOTHING = 0xFFFFFFFFFFFFFFFF  # attach.have: "I hold nothing" (§5)
WINDOW = 1 << 20              # what this side takes unacked (§7)
MAX = 64 << 20                # the largest frame it accepts (§3)
T = {name: t for t, (name, _) in BODY.items()}
DETACH = b"\x1c"              # ctrl+\
# what a program may have left switched on in the terminal this runs in
TIDY = b"\x1b[?1049l\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l\x1b[?2004l\x1b[?25h\x1b[m"


def say(text):
    os.write(1, ("\r\n\x1b[2m[" + text + "]\x1b[m\r\n").encode())


def winsize():
    rows, cols, _, _ = struct.unpack("HHHH", fcntl.ioctl(1, termios.TIOCGWINSZ, b"\0" * 8))
    return (cols or 80, rows or 24)


class Link:
    """§2.1: a command whose stdin and stdout are the link."""

    def __init__(self, argv):
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        self.fd, self.buf = self.p.stdout.fileno(), b""

    def send(self, name, tab, *fields):
        frame = encode(T[name], tab, list(fields))
        try:
            while frame:
                frame = frame[os.write(self.p.stdin.fileno(), frame):]
        except OSError:
            pass  # the link is gone: reading it says so

    def read(self):
        """The messages that arrived, or None: the link ended, or what came is not THP."""
        chunk = os.read(self.fd, 1 << 16)
        if not chunk:
            return None
        self.buf += chunk
        got = []
        while len(self.buf) >= 4:
            (n,) = struct.unpack_from("<I", self.buf)
            if n < 9 or n > MAX:
                return None
            if len(self.buf) < 4 + n:
                break
            type_, tab = struct.unpack_from("<BQ", self.buf, 4)
            body, self.buf = self.buf[13:4 + n], self.buf[4 + n:]
            if type_ in BODY:  # §3 rule 1: a type not known is skipped
                r = Reader(body)
                got.append((BODY[type_][0], tab, [r.get(t) for t in BODY[type_][1]]))
        return got

    def close(self):
        for f in (self.p.stdin, self.p.stdout):
            try:
                f.close()
            except OSError:
                pass
        try:
            self.p.wait(1)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()


class Term:
    def __init__(self, tab, new, argv):
        self.tab, self.new, self.argv = tab, new, argv
        self.at = NOTHING     # the offset this side has read the tab's output up to
        self.acked = 0
        self.shown = False    # attached on this link, and nobody took it
        self.taken = False    # another terminal has it (error 5): never taken back unasked (§8)
        self.size = winsize()
        self.instance = None
        self.version = 0
        self.asked = False    # `open` was sent on this link
        self.code = None      # set: done, exit with it

    def attach(self, link):
        have = NOTHING if self.version < 2 and self.taken else self.at  # §8 rule 4
        link.send("attach", self.tab, self.size[0], self.size[1], have, ["vt"], 0)
        if have == NOTHING:
            self.at = 0  # no snapshot may come at all: `out` from 0 is then the tab
        self.acked = self.at
        self.shown, self.taken = True, False

    def on(self, link, name, tab, f):
        if name == "hello":
            self.version = f[0]
            inst = next((c[9:] for c in f[3] if c.startswith("instance=")), None)
            if self.instance is not None and inst != self.instance and self.tab is not None:
                say("the host started again: its tabs went with it")  # §5 `instance`
                self.tab, self.at, self.taken = None, NOTHING, False
            self.instance = inst
        elif name == "tabs":
            live = {t[0]: t for t in f[0] if t[6] != 2}
            if self.shown or self.taken:
                if self.tab not in live:
                    self.code = 0  # (its `ended` said so first, if it was shown)
            elif self.tab is not None:
                if self.tab in live:
                    self.attach(link)
                else:
                    say("no tab %d there" % self.tab)
                    self.code = 1
            else:
                free = [i for i, t in live.items() if t[6] == 0]
                if free and not self.new:
                    self.tab = free[0]
                    self.attach(link)
                elif not self.asked:
                    self.asked = True  # `opened` brings its id
                    link.send("open", 0, 1, self.size[0], self.size[1], "", self.argv, [], 0, "")
        elif name == "opened":
            if tab == 0 or f[1]:
                say("the host opened no tab: " + (f[1] or "it did not say why"))
                self.code = 1
            else:
                self.tab = tab
                self.attach(link)
        elif tab != self.tab or self.tab is None:
            if name == "ping":
                link.send("pong", 0, f[0])
            elif name == "error" and tab == 0:
                say("the host says: " + f[1])
        elif name == "snapshot" and self.shown:
            # the screen at `at`, from an empty one: this terminal's own is emptied first
            os.write(1, b"\x1b[!p\x1b[H\x1b[2J\x1b[3J" + bytes.fromhex(f[4]["bytes"]))
            self.at, self.acked = f[0], None
            if (f[2], f[3]) != self.size:  # §8 rule 3: read at its size, then say this one's again
                link.send("size", self.tab, self.size[0], self.size[1], 0, 0)
        elif name == "out" and self.shown:
            data = bytes.fromhex(f[0]["bytes"])
            os.write(1, data)
            self.at += len(data)
        elif name == "ended":
            os.write(1, TIDY)
            say("ended: %d" % f[0])
            self.code = 0 if f[0] == 0 else 1
        elif name == "error":
            if f[0] == 5:  # §8: say where it went, offer it back, and wait for the user's word
                self.shown, self.taken = False, True
                os.write(1, TIDY)
                say("tab %d is shown by another terminal now: enter takes it back, q leaves it there" % self.tab)
            elif f[0] in (1, 3):
                say("tab %d: %s" % (self.tab, f[1] or ("it is gone" if f[0] == 1 else "another terminal keeps it")))
                self.code = 1
            elif f[0] != 8:  # (8: the screen that follows may not be exact; it is shown all the same)
                say("tab %d: %s" % (self.tab, f[1]))

    def serve(self, link):
        """One link, until it ends ("lost") or this is done ("done")."""
        link.send("hello", 0, 2, "thp_term 0.1", "", ["window=%d" % WINDOW])  # §4.1: the terminal speaks first
        self.shown = self.asked = False
        while self.code is None:
            ready, _, _ = select.select([0, link.fd], [], [], 0.2)
            if winsize() != self.size:
                self.size = winsize()
                if self.shown:
                    link.send("size", self.tab, self.size[0], self.size[1], 0, 0)
            if link.fd in ready:
                msgs = link.read()
                if msgs is None:
                    return "lost"
                for name, tab, f in msgs:
                    self.on(link, name, tab, f)
                if self.shown and self.at != self.acked:  # §7: what was drawn, not what arrived
                    link.send("ack", self.tab, self.at)
                    self.acked = self.at
            if 0 in ready:
                keys = os.read(0, 1 << 16)
                if not keys or DETACH in keys:
                    if self.shown:
                        link.send("detach", self.tab)
                    os.write(1, TIDY)
                    say("detached: tab %s runs on" % self.tab)
                    self.code = 0
                elif self.taken:
                    if keys in (b"\r", b"\n"):
                        self.attach(link)
                    elif keys in (b"q", b"Q"):
                        self.code = 0
                elif self.shown:
                    link.send("in", self.tab, {"bytes": keys.hex()})
        link.send("bye", 0)
        return "done"


def main():
    args = sys.argv[1:]
    tab, new, argv = None, False, []
    while args and args[0] != "--":
        if args[0] == "--tab" and len(args) > 1:
            tab, args = int(args[1]), args[2:]
        elif args[0] == "--new":
            new, args = True, args[1:]
        elif args[0] == "--run" and len(args) > 1:
            argv, args = argv + [args[1]], args[2:]
        else:
            args = []
    if len(args) < 2 or not os.isatty(0) or not os.isatty(1):
        sys.stderr.write(__doc__)
        return 2
    was = termios.tcgetattr(0)
    tty.setraw(0)
    term = Term(tab, new, argv)
    try:
        while True:
            link = Link(args[1:])
            why = term.serve(link)
            link.close()
            if why == "done":
                return term.code
            # §6: every screen is kept, and the tab is asked for again from where this side is
            say("the link dropped: trying again (ctrl+\\ gives up)")
            until = time.monotonic() + 1
            while time.monotonic() < until:
                if select.select([0], [], [], 0.1)[0] and DETACH in os.read(0, 1 << 16):
                    return 1
    finally:
        termios.tcsetattr(0, termios.TCSADRAIN, was)


if __name__ == "__main__":
    sys.exit(main())
