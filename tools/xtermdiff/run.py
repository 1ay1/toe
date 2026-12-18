#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Differential test: toe's SCREEN against a real xterm.

    python3 tools/xtermdiff/run.py [--n 2000] [--seed 1] [--toe build/toe_xtrace]

xterm is the reference toe follows (its source is cited throughout
src/term/screen.cpp, and esctest2 is xterm's own suite). Where esctest2
checks one behaviour at a time, this generates random streams of the
controls both implement -- cursor motion, margins and origin mode, the
pending wrap, insert/delete/erase, scrolling, tabs, the alternate screen,
DECSC/DECRC, IRM, rectangles, wide glyphs, line attributes -- plays each on
xterm (headless, under Xvfb) and on toe, and compares the screen and the
cursor position report. A case that differs is minimised (tokens dropped
while it still differs) and printed with both screens.

xterm answers CSI 6n and, for every cell, DECRQCRA over that one cell
(XTCHECKSUM 19: the code point itself, no attributes) -- its own account
of its screen; tools/xtermdiff/driver.py runs inside it and asks. toe's
side, tools/xtermdiff/toe_xtrace.cpp (built as toe_xtrace with the tools),
asks toe the same questions. (xterm's MC 0 printer was the first channel:
it drops cells -- an orphaned wide glyph's half, and, after a reverse
scroll or an inserted line, cells ICH moved -- so it reported differences
that weren't there.)

Needs: xterm (patch 400+), Xvfb. The X server is private (its own display,
no TCP), and nothing is shown anywhere.

Kept out of the grammar (toe differs from xterm on purpose, or the stream
would make xterm do something besides draw):
  K1  DECCOLM and window ops (they resize the window)
  K2  combining marks and emoji clusters: toe joins grapheme clusters
      (mode 2027), xterm combines by wcwidth
  K3  SGR, colours, OSC: not compared (XTCHECKSUM 19 leaves attributes out)
  K4  DEC line attributes (ESC # 3/4/6): after a wrap off a double-size
      line, xterm keeps that line's half-width bound for the rest of the
      same write (dotext computes the LineData once per chunk) -- the next
      line, single width, wraps at half. toe doesn't copy the bug; its
      double-size lines are checked in tests/screen_state_test.cpp
  K8  reverse wraparound (?45): xterm's BS can take the cursor above the
      top row (it then reports row 0) and stop answering; esctest2 checks
      toe's reverse wrap
Counted apart (reported, not failures):
  K5  a wide glyph that wraps for want of room leaves the last column
      blank in toe (as Ghostty and kitty, and a resize can tell padding from
      text); xterm leaves whatever the cell held
Seen, and left in the grammar (xterm's side -- a DIFF is adjudicated
against these before it is called a toe bug):
  K6  on a line a scroll brought in (SU, SD, IL, DL, RI, a line feed at
      the bottom), xterm's own readback -- DECRQCRA, and MC 0 printing --
      disagrees with what it DRAWS after ICH, DCH, ECH or IRM: a screenshot of
      `CSI 4 h CSI 4 T wsi CSI Z 8` shows 8wsi (as toe), DECRQCRA reads 8si.
      --no-shift leaves those controls out
  K7  rectangle corners left out under DECOM: xterm adds the margin to the
      default as well (xtermParseRect, limitedParseRow), so the rectangle
      lands past the region; DEC's default is the region's corner. The
      grammar always gives the corners"""
import argparse, os, random, re, shutil, struct, subprocess, sys, tempfile, time, unicodedata

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))

# ── the grammar ─────────────────────────────────────────────────────────────

WIDE = ["\u6f22", "\u5b57", "\uff21", "\u3042"]
NO_SHIFT = False   # --no-shift


def csi(*params, final, priv=""):
    return ("\x1b[" + priv + ";".join(str(p) for p in params) + final).encode()


def num(r, hi=12):
    k = r.random()
    if k < 0.1:
        return 0
    if k < 0.85:
        return r.randint(1, hi)
    return r.choice([99, 200, 1000, 65535])


def token(r, cols, rows):
    k = r.random()
    if k < 0.24:   # text
        n = r.choice([1, 1, 2, 3, 5, 8, cols - 1, cols, cols + 3])
        s = "".join(r.choice("abcdefghijklmnopqrstuvwxyz0123456789") for _ in range(max(n, 1)))
        return s.encode()
    if k < 0.30:
        return "".join(r.choice(WIDE) for _ in range(r.randint(1, 4))).encode()
    if k < 0.40:
        return r.choice([b"\r", b"\n", b"\b", b"\t", b"\x0b", b"\x0c", b"\r\n"])
    if k < 0.50:   # cursor motion
        f = r.choice("ABCDEFGHfdea`IZ")
        if f in "Hf":
            return csi(num(r, rows + 2), num(r, cols + 2), final=f)
        return csi(num(r, 8), final=f)
    if k < 0.58:   # erase / insert / delete
        f = r.choice("JKLMST" if NO_SHIFT else "JKXLM@PST")
        if f in "JK":
            return csi(r.choice([0, 1, 2]), final=f)
        return csi(num(r, 6), final=f)
    if k < 0.64:   # margins
        t = r.choice(["stbm", "stbm", "slrm", "reset"])
        if t == "stbm":
            return csi(num(r, rows + 1), num(r, rows + 1), final="r")
        if t == "slrm":
            return csi(num(r, cols + 1), num(r, cols + 1), final="s")
        return csi(final="r")
    if k < 0.74:   # modes
        m = r.choice([6, 6, 7, 7, 69, 69, 1049, 47, 1047])
        return csi(m, final=r.choice("hl"), priv="?")
    if k < 0.78:
        return csi(20 if NO_SHIFT else r.choice([4, 20]), final=r.choice("hl"))   # IRM, LNM
    if k < 0.84:   # ESC
        return r.choice([b"\x1b7", b"\x1b8", b"\x1bD", b"\x1bE", b"\x1bM", b"\x1bH",
                         b"\x1b#8", b"\x1b6", b"\x1b9"])
    if k < 0.87:   # tab stops
        return r.choice([csi(0, final="g"), csi(3, final="g"), b"\x1bH"])
    if k < 0.89:   # REP
        return csi(num(r, 20), final="b")
    if k < 0.91:   # SCOSC / SCORC (CSI s without params, DECLRMM off)
        return r.choice([b"\x1b[s", b"\x1b[u"])
    if k < 0.93:   # DECSTR
        return b"\x1b[!p"
    if k < 0.96:   # rectangles: DECFRA, DECERA, DECCRA, DECIC, DECDC
        # (no 0 / omitted corner: with DECOM set, xterm adds the margin to
        # the DEFAULT too, putting it past the region -- K7)
        t, l, b, rr = (max(1, num(r, n)) for n in (rows + 1, cols + 1, rows + 1, cols + 1))
        return r.choice([
            ("\x1b[%d;%d;%d;%d;%d$x" % (r.choice([ord("x"), ord("#"), ord("Q")]), t, l, b, rr)).encode(),
            ("\x1b[%d;%d;%d;%d$z" % (t, l, b, rr)).encode(),
            ("\x1b[%d;%d;%d;%d;1;%d;%d;1$v" % (t, l, b, rr, num(r, rows), num(r, cols))).encode(),
        ] + ([] if NO_SHIFT else [csi(num(r, 4), final="'}"), csi(num(r, 4), final="'~")]))
    # ESC # 5 (single width: a no-op, the only line attribute kept, K4)
    return b"\x1b#5"


def case(r, cols, rows):
    return [token(r, cols, rows) for _ in range(r.randint(1, 24))]


# ── the two sides ───────────────────────────────────────────────────────────

def pack(cases):
    out = bytearray()
    for c in cases:
        b = b"".join(c)
        out += struct.pack("<I", len(b)) + b
    return bytes(out)


def parse(raw):
    """[(cpr, [[code, ...] per row])]: each cell the code point DECRQCRA
    gave for it (0: never written)."""
    recs = raw.split(b"\n\x00\n")
    out = []
    for rec in recs[:-1] if recs and recs[-1] == b"" else recs:
        if not rec.strip():
            continue
        head, _, body = rec.partition(b"\n")
        # (a cell never written reads 0 in xterm, a written blank 0x20; on the
        # screen they are the same blank, and toe doesn't keep the difference)
        grid = [tuple(int(v, 16) or 0x20 for v in l.split()) for l in body.decode().split("\n") if l.strip()]
        out.append((head.decode(), grid))
    return out


class Xterm:
    def __init__(self, tmp):
        self.tmp = tmp
        self.hung = None
        self.display = None
        for n in range(91, 140):
            if not os.path.exists("/tmp/.X11-unix/X%d" % n) and not os.path.exists("/tmp/.X%d-lock" % n):
                self.display = n
                break
        if self.display is None:
            sys.exit("no free X display")
        self.xvfb = subprocess.Popen(
            ["Xvfb", ":%d" % self.display, "-nolisten", "tcp", "-screen", "0", "1600x1200x24"],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        for _ in range(200):
            if os.path.exists("/tmp/.X11-unix/X%d" % self.display):
                break
            time.sleep(0.02)

    def run(self, cases, cols, rows):
        cfile = os.path.join(self.tmp, "cases.bin")
        res = os.path.join(self.tmp, "xterm.out")
        with open(cfile, "wb") as f:
            f.write(pack(cases))
        if os.path.exists(res):
            os.unlink(res)
        env = dict(os.environ, DISPLAY=":%d" % self.display, LANG="C.UTF-8", LC_ALL="C.UTF-8")
        # allowWindowOps: DECRQCRA is one (ewGetChecksum); the grammar has no
        # window op that would move or resize anything
        xrm = ["decTerminalID: vt520", "allowWindowOps: true", "c132: false", "titeInhibit: false"]
        argv = ["timeout", str(60 + len(cases) // 5), "xterm", "-geometry", "%dx%d" % (cols, rows), "-u8"]
        for x in xrm:
            argv += ["-xrm", "XTerm*" + x]
        argv += ["-e", sys.executable, os.path.join(HERE, "driver.py"), cfile, res, str(cols), str(rows)]
        subprocess.run(argv, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if not os.path.exists(res):
            self.hung = "no xterm"
            return []
        with open(res, "rb") as f:
            raw = f.read()
        recs = raw.split(b"\n\x00\n")
        self.hung = None
        if len(recs) >= 2 and recs[-2].startswith(b"HUNG"):
            self.hung = recs[-2].decode()
            raw = b"\n\x00\n".join(recs[:-2]) + (b"\n\x00\n" if len(recs) > 2 else b"")
        return parse(raw)

    def close(self):
        # SIGTERM: the server removes its socket and lock file on the way out
        self.xvfb.terminate()
        try:
            self.xvfb.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.xvfb.kill()
            self.xvfb.wait()


def toe_run(toe, tmp, cases, cols, rows):
    cfile = os.path.join(tmp, "toe_cases.bin")
    with open(cfile, "wb") as f:
        f.write(pack(cases))
    out = subprocess.run([toe, cfile, str(cols), str(rows)], stdout=subprocess.PIPE, check=True).stdout
    return parse(out)


# ── comparing, minimising ───────────────────────────────────────────────────

def differs(a, b):
    return a != b


def wide(cp):
    return unicodedata.east_asian_width(chr(cp)) in "WF"


def padding_only(x, t, cols, stream=b""):
    """K5: every difference is a cell toe left blank where xterm kept what
    was there, in the last column, in a case that printed a wide glyph (the
    one that wrapped for want of room -- later lines may have moved or
    erased it). toe blanks the cell, as Ghostty (a spacer head) and kitty
    do, and a resize can tell it is padding; xterm leaves the old cell."""
    if x[0] != t[0] or len(x[1]) != len(t[1]):
        return False
    if not any(wide(ord(ch)) for ch in stream.decode("utf-8", "replace")):
        return False
    for xr, tr in zip(x[1], t[1]):
        for c, (a, b) in enumerate(zip(xr, tr)):
            # (the cell before the last too, when xterm has a wide glyph's
            # first half there: the blank dissolved the pair ending at the
            # margin)
            if a != b and (b != 0x20 or not (c == cols - 1 or (c == cols - 2 and wide(a)))):
                return False
    return True


def minimise(xt, toe, tmp, toks, cols, rows):
    """Greedy: drop one token at a time while the case still differs. Each
    round plays every candidate in ONE xterm batch."""
    while len(toks) > 1:
        cands = [toks[:i] + toks[i + 1:] for i in range(len(toks))]
        xs = xt.run(cands, cols, rows)
        ts = toe_run(toe, tmp, cands, cols, rows)
        for c, x, t in zip(cands, xs, ts):
            if differs(x, t) and not padding_only(x, t, cols, b"".join(c)):
                toks = c
                break
        else:
            return toks
    return toks


def cell_text(row):
    # what a row reads as: each code point, a never-written cell as '.'
    return "".join("." if c == 0 else chr(c) if c >= 0x20 else "?" for c in row)


def show(toks, x, t):
    print("  stream: " + repr(b"".join(toks))[1:])
    print("  xterm %s" % x[0])
    print("  toe   %s" % t[0])
    n = max(len(x[1]), len(t[1]))
    for i in range(n):
        a = x[1][i] if i < len(x[1]) else ()
        b = t[1][i] if i < len(t[1]) else ()
        mark = " " if a == b else "*"
        print("  %s |%s| |%s|" % (mark, cell_text(a), cell_text(b)))
        if a != b:
            cells = [k for k in range(max(len(a), len(b))) if (a[k:k + 1] or (None,)) != (b[k:k + 1] or (None,))]
            print("      columns %s: xterm %s, toe %s" % (
                cells, ["%04X" % a[k] for k in cells if k < len(a)], ["%04X" % b[k] for k in cells if k < len(b)]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--toe", default=None, help="toe_xtrace (default: build/toe_xtrace, $TOE_XTRACE)")
    ap.add_argument("--sizes", default="20x6,9x4")
    ap.add_argument("--show", type=int, default=12, help="minimise and print this many differences")
    ap.add_argument("--no-shift", action="store_true",
                    help="leave out ICH, DCH, ECH, IRM, DECIC, DECDC (xterm's readback of them is off: K6)")
    a = ap.parse_args()
    global NO_SHIFT
    NO_SHIFT = a.no_shift
    toe = a.toe or os.environ.get("TOE_XTRACE") or os.path.join(ROOT, "build", "toe_xtrace")
    if not os.path.exists(toe):
        sys.exit("no toe_xtrace at %s (build the tools, or pass --toe)" % toe)
    for tool in ("xterm", "Xvfb"):
        if not shutil.which(tool):
            sys.exit("needs %s" % tool)
    tmp = tempfile.mkdtemp(prefix="xtermdiff-")
    xt = Xterm(tmp)
    r = random.Random(a.seed)
    total = bad = shown = k5 = 0
    try:
        for size in a.sizes.split(","):
            cols, rows = (int(v) for v in size.split("x"))
            cases = [case(r, cols, rows) for _ in range(a.n)]
            for lo in range(0, len(cases), 500):
                batch = cases[lo:lo + 500]
                xs = []
                while len(xs) < len(batch):
                    got = xt.run(batch[len(xs):], cols, rows)
                    xs += got
                    if len(xs) < len(batch):
                        stuck = batch[len(xs)]
                        print("xterm didn't answer (%s): %s" % (xt.hung or "exited", repr(b"".join(stuck))[1:]))
                        xs.append(None)
                ts = toe_run(toe, tmp, batch, cols, rows)
                for toks, x, t in zip(batch, xs, ts):
                    if x is None:
                        continue
                    total += 1
                    if not differs(x, t):
                        continue
                    if padding_only(x, t, cols, b"".join(toks)):
                        k5 += 1
                        continue
                    bad += 1
                    if shown < a.show:
                        shown += 1
                        m = minimise(xt, toe, tmp, toks, cols, rows)
                        mx = xt.run([m], cols, rows)
                        mt = toe_run(toe, tmp, [m], cols, rows)[0]
                        print("DIFF %dx%d (%d tokens, minimised from %d):" % (cols, rows, len(m), len(toks)))
                        if mx:
                            show(m, mx[0], mt)
                        else:
                            print("  stream: %s\n  (xterm didn't answer it alone)" % repr(b"".join(m))[1:])
    finally:
        xt.close()
        shutil.rmtree(tmp, ignore_errors=True)
    print("%d cases, %d differ from xterm (and %d only by K5, wide-glyph padding)" % (total, bad, k5))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
