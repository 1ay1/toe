#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# Runs INSIDE the reference xterm (tools/xtermdiff/run.py starts it): plays
# each case, then asks xterm two things -- where its cursor is (CSI 6n) and
# what each cell holds (DECRQCRA on that one cell, with XTCHECKSUM 19: not
# negated, no attributes, the full code point). The cell queries are what
# xterm itself answers about its screen, so nothing is lost the way MC 0's
# printer loses cells.
#
#   driver.py <cases.bin> <results> <cols> <rows>
import os, select, struct, sys, termios, tty

cases_path, out_path = sys.argv[1], sys.argv[2]
cols, rows = int(sys.argv[3]), int(sys.argv[4])
fd = sys.stdin.fileno()
old = termios.tcgetattr(fd)
tty.setraw(fd)
# no LF -> CRLF on the way out: the case's bytes reach xterm as written
attrs = termios.tcgetattr(1)
attrs[1] &= ~termios.OPOST
termios.tcsetattr(1, termios.TCSANOW, attrs)


def w(b):
    while b:
        n = os.write(1, b)
        b = b[n:]


pending = b""


def read_until(final):
    # xterm answers at once; a case that leaves it unable to ends the run
    # (run.py skips that case)
    global pending
    while final not in pending:
        r, _, _ = select.select([fd], [], [], 5.0)
        if not r:
            return None
        pending += os.read(fd, 65536)
    i = pending.index(final) + len(final)
    got, pending = pending[:i], pending[i:]
    return got


QUERIES = b"".join(b"\x1b[%d;1;%d;%d;%d;%d*y" % (r * cols + c + 1, r + 1, c + 1, r + 1, c + 1)
                   for r in range(rows) for c in range(cols))

with open(cases_path, "rb") as f:
    data = f.read()
out = open(out_path, "wb")
i = 0
while i < len(data):
    (ln,) = struct.unpack_from("<I", data, i)
    i += 4
    case = data[i:i + ln]
    i += ln
    # A full reset between cases (toe's side starts each on a fresh
    # terminal). RIS resets the buffer in use; the alternate one keeps its
    # text and its saved cursor in xterm, so it is cleared and its cursor
    # saved at home by hand first.
    w(b"\x1bc\x1b[?47h\x1b[2J\x1b7\x1b[?47l\x1bc")
    w(case)
    w(b"\x1b[6n")
    cpr = read_until(b"R")
    if cpr is None:
        out.write(b"HUNG cpr\n\x00\n")
        break
    # the cells: page coordinates (DECOM off), one DECRQCRA each
    w(b"\x1b[?6l\x1b[19#y" + QUERIES)
    cells = []
    for _ in range(rows * cols):
        rep = read_until(b"\x1b\\")
        if rep is None:
            break
        cells.append(rep[rep.index(b"!~") + 2:-2].decode())
    if len(cells) != rows * cols:
        out.write(b"HUNG cells\n\x00\n")
        break
    grid = "\n".join(" ".join(cells[r * cols:(r + 1) * cols]) for r in range(rows))
    out.write(b"CPR " + cpr.replace(b"\x1b", b"\\e") + b"\n" + grid.encode() + b"\n\x00\n")
    out.flush()
out.close()
termios.tcsetattr(fd, termios.TCSANOW, old)
