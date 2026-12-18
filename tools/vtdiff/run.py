#!/usr/bin/env python3
"""Differential test: toe's VT parser against Alacritty's `vte` (0.15).

    python3 tools/vtdiff/run.py [--n 200000] [--seed 1]

Builds both tracers (oracle/ with cargo, toe_trace.cpp with c++), generates
streams from a VT grammar -- well-formed sequences of every kind plus the
damage real streams carry: sequences cut short, controls / ESC / CAN / SUB
inside them, strings abandoned, UTF-8 broken and interrupted -- feeds both
parsers the same bytes at the same chunk boundaries, and compares what they
do.

The two parsers agree by design on all of it except a few documented
choices, which are normalised here (vte's side unless noted) or kept out of
the grammar. Anything else that differs is a failure, printed with its input.

Normalised:
  N1  vte executes a raw C1 byte (0x80-0x9F) in text; toe (UTF-8 terminal,
      as xterm in UTF-8 mode) prints U+FFFD for it          -> X(80..9f) = P(fffd)
  N2  vte prints DEL in text; toe executes it               -> P(7f) = X(7f)
  N3  vte dispatches an OSC or ends a DCS on ANY exit from the string (ESC,
      CAN, SUB: Williams' osc_end / unhook); toe dispatches only on a real
      terminator (BEL, ST) -- a cut OSC 52 or OSC 8 must not take effect.
      The oracle (fed a byte at a time, so it sees what ended the string)
      reports only strings ended by BEL or ST.
  N4  ST itself: vte reports ESC \\ as an ESC dispatch, toe (after a string)
      doesn't                                                -> both dropped
  N5  vte has no APC (kitty graphics); toe dispatches it     -> toe's dropped
  N6  vte drops non-ASCII bytes and DEL from a DCS payload; toe keeps them
      (a DCS may carry UTF-8)                                -> compared without
  N7  a sequence vte marks `ignore` (too many intermediates) toe doesn't
      dispatch at all                                         -> vte's dropped
Kept out of the grammar (toe differs on purpose; unit-tested instead):
  G1  UTF-8-encoded C1 (C2 80..C2 9F): toe drops it silently (xterm), vte
      executes it
  G2  8-bit ST 0x9C inside a string: toe ends the string (unless it's a
      UTF-8 continuation), vte has no 8-bit ST in an OSC
  G3  ':' right after CSI: toe ignores the sequence (Williams), vte reads a
      sub-parameter; bytes >= 0x80 inside a CSI: toe ignores the sequence,
      vte skips the byte
  G4  more than 32 CSI params (vte's cap), more than 2 intermediates with a
      private marker (vte counts the marker as one)
  G5  a DCS header out of order (a marker after a param, a param after an
      intermediate) or with a byte >= 0x80: vte ignores the DCS, toe reads it
      (or the reverse)
G3-G5 can still arise when a sequence cut short glues onto the next token;
scope() finds those streams at the byte level and leaves them out.

vte 0.15 bug found on the way (worked around by feeding vte a byte at a
time): a UTF-8 character split across two advance() calls, followed by more
text in the same call, loses the text after it -- advance_partial_utf8
returns every valid byte it copied as consumed but prints only the first
character (DF | 88 0D D5 84 never executes the CR).
"""
import argparse, os, random, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))


def build(include):
    subprocess.run(["cargo", "build", "-q", "--release"], cwd=os.path.join(HERE, "oracle"), check=True)
    exe = os.path.join(HERE, "oracle", "target", "release", "vtdiff-oracle")
    toe = os.path.join(HERE, "oracle", "target", "toe_trace")
    src = os.path.join(HERE, "toe_trace.cpp")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-O2", "-I", include, src, "-o", toe], check=True)
    return exe, toe


# ── the grammar ─────────────────────────────────────────────────────────────

def utf8_char(r):
    while True:
        k = r.random()
        if k < 0.4:
            cp = r.randrange(0xA0, 0x800)
        elif k < 0.85:
            cp = r.randrange(0x800, 0x10000)
            if 0xD800 <= cp < 0xE000:
                continue
        else:
            cp = r.randrange(0x10000, 0x110000)
        return chr(cp).encode()


def bad_utf8(r):
    return r.choice([
        bytes([r.randrange(0xC2, 0xF5)]),                      # a lone lead
        bytes([r.randrange(0x80, 0xC0)]),                      # a stray continuation (C1 range too: N1)
        bytes([r.choice([0xC0, 0xC1]), r.randrange(0x80, 0xC0)]),  # overlong 2-byte
        b"\xe0" + bytes([r.randrange(0x80, 0xA0)]) + b"\x80",  # overlong 3-byte
        b"\xed" + bytes([r.randrange(0xA0, 0xC0)]) + b"\x80",  # surrogate
        b"\xf4" + bytes([r.randrange(0x90, 0xC0)]) + b"\x80\x80",  # > U+10FFFF
        bytes([r.randrange(0xF5, 0x100)]),                     # never valid
        utf8_char(r)[:-1],                                     # a character cut short
    ])


def text(r):
    out = b""
    for _ in range(r.randrange(1, 12)):
        k = r.random()
        if k < 0.55:
            out += bytes(r.randrange(0x20, 0x7F) for _ in range(r.randrange(1, 8)))
        elif k < 0.8:
            out += utf8_char(r)
        else:
            out += bad_utf8(r)
    return out


def c0(r):
    return bytes([r.choice([0x00, 0x05, 0x07, 0x08, 0x09, 0x0A, 0x0D, 0x0E, 0x0F, 0x18, 0x1A, 0x1F, 0x7F])])


def csi(r):
    marker = bytes([r.choice(b"<=>?")]) if r.random() < 0.3 else b""
    params, count = [], 0
    for _ in range(r.randrange(0, 9)):
        p = str(r.choice([0, 1, 2, 5, 38, 255, 65535, 65536, 999999])) if r.random() < 0.8 else ""
        subs = []
        if r.random() < 0.15:
            subs = [str(r.randrange(0, 300)) if r.random() < 0.8 else "" for _ in range(r.randrange(1, 4))]
        params.append(":".join([p] + subs))
        count += 1 + len(subs)
    ps = ";".join(params).encode()
    if ps.startswith(b":"):
        ps = b"0" + ps                                         # G3
    inter = bytes(r.choice(b" !\"#$%&'()*+,-./") for _ in range(r.choice([0, 0, 0, 1, 1, 2, 3])))
    if marker and len(inter) > 1:
        inter = inter[:1]                                      # G4
    final = bytes([r.randrange(0x40, 0x7F)])
    return b"\x1b[" + marker + ps + inter + final


def esc(r):
    inter = bytes(r.choice(b" !\"#$%&'()*+,-./") for _ in range(r.choice([0, 0, 1, 1, 2, 3])))
    while True:
        f = r.randrange(0x30, 0x7F)
        if f not in b"[]P_X^":
            return b"\x1b" + inter + bytes([f])


def string_payload(r, kind):
    out = b""
    for _ in range(r.randrange(0, 10)):
        k = r.random()
        if k < 0.6:
            out += bytes(r.randrange(0x20, 0x7F) for _ in range(r.randrange(1, 10)))
        elif k < 0.75 and kind != "dcs":
            ch = utf8_char(r)
            if 0x9C not in ch:
                out += ch                                       # G2
        elif k < 0.85:
            out += bytes([r.choice([0x01, 0x08, 0x0A, 0x0D, 0x1F])])
        elif kind == "osc":
            out += b";"
    return out


def string_seq(r):
    kind = r.choice(["osc", "osc", "dcs", "apc", "pm", "sos"])
    intro = {"osc": b"\x1b]", "dcs": b"\x1bP", "apc": b"\x1b_", "pm": b"\x1b^", "sos": b"\x1bX"}[kind]
    if kind == "dcs":
        hdr = (bytes([r.choice(b"<=>?")]) if r.random() < 0.2 else b"") + ";".join(str(r.randrange(0, 9)) for _ in range(r.randrange(0, 3))).encode()
        hdr += bytes(r.choice(b"$+!") for _ in range(r.choice([0, 1])))
        hdr += bytes([r.choice(b"qpr|{")])
        intro += hdr
    body = string_payload(r, kind)
    if kind == "osc" and body.count(b";") > 14:
        body = body.replace(b";", b"x")
    end = r.random()
    if end < 0.4:
        term = b"\x1b\\"
    elif end < 0.6 and kind == "osc":
        term = b"\x07"
    elif end < 0.7:
        term = bytes([r.choice([0x18, 0x1A])])                 # cancelled
    elif end < 0.85:
        term = b"\x1b" + bytes([r.choice(b"[]7c(")])           # abandoned by another sequence
    else:
        term = b""                                              # never ended (the next token decides)
    return intro + body + term


def damage(r, seq):
    """A sequence as a broken stream has it: cut short, or with a control,
    ESC, CAN or SUB inside."""
    k = r.random()
    if k < 0.7 or len(seq) < 3:
        return seq
    at = r.randrange(2, len(seq))
    if k < 0.8:
        return seq[:at]
    return seq[:at] + r.choice([c0(r), b"\x1b", b"\x18", b"\x1a", b"\x7f"]) + seq[at:]


def stream(r):
    out = b""
    for _ in range(r.randrange(1, 14)):
        k = r.random()
        if k < 0.3:
            out += text(r)
        elif k < 0.4:
            out += c0(r)
        elif k < 0.65:
            out += damage(r, csi(r))
        elif k < 0.75:
            out += damage(r, esc(r))
        elif k < 0.95:
            out += damage(r, string_seq(r))
        else:
            out += b"\x1b"
    # G1: no C1 written as UTF-8 anywhere (a lone C2 lead from one token may
    # meet a 80..9F from the next)
    b = bytearray(out)
    for i in range(len(b) - 1):
        if b[i] == 0xC2 and 0x80 <= b[i + 1] <= 0x9F:
            b[i + 1] = 0xA0
    # G2/G3 hold per token; a token cut short can glue onto the next, so
    # also: no 0x9C anywhere a string could be open, no ':' after CSI
    out = bytes(b).replace(b"\x9c", b"\xa0").replace(b"\x1b[:", b"\x1b[0:")
    return out


# ── normalisation ───────────────────────────────────────────────────────────

def scope(s):
    """False if the stream reaches G3-G5 anywhere (a cut sequence glued onto
    the next token can): a tiny tracker of where each byte lands."""
    st, inter, marker, first, sawi, hdr = "g", 0, False, False, False, 0
    for b in s:
        if st in ("osc", "str", "dcs"):
            if b == 0x1B:
                st = "esc"
            elif b in (0x18, 0x1A) or (b == 0x07 and st == "osc"):
                st = "g"
            continue
        if b == 0x1B:
            st, inter = "esc", 0
            continue
        if b in (0x18, 0x1A):
            st = "g"
            continue
        if st == "g":
            continue
        if st == "esc":
            if b == 0x5B:
                st, inter, marker, first = "csi", 0, False, True
            elif b == 0x5D:
                st = "osc"
            elif b == 0x50:
                st, sawi, hdr, first = "dcsh", False, 0, True
            elif b in b"_X^":
                st = "str"
            elif 0x20 <= b <= 0x2F:
                st = "esci"
            elif 0x30 <= b <= 0x7E:
                st = "g"
            continue
        if st == "esci":
            if 0x30 <= b <= 0x7E:
                st = "g"
            continue
        if st == "csi":
            if b >= 0x80 or (first and b == 0x3A):
                return False                                   # G3
            if first and 0x3C <= b <= 0x3F:
                marker = True
            elif 0x20 <= b <= 0x2F:
                inter += 1
                if marker and inter >= 2:
                    return False                               # G4
            elif 0x40 <= b <= 0x7E:
                st = "g"
            if b >= 0x20:
                first = False
            continue
        if st == "dcsh":
            if b >= 0x80:
                return False                                   # G5
            if 0x3C <= b <= 0x3F and not first:
                return False
            if 0x30 <= b <= 0x3F and sawi:
                return False
            if 0x20 <= b <= 0x2F:
                sawi = True
            if 0x40 <= b <= 0x7E:
                st = "dcs"
            if b >= 0x20:
                first = False
                hdr += 1
                if hdr > 30:
                    return False
            continue
    return True


def norm_vte(line):
    t = line.split()
    out, ignored = [], False
    for tok in t:
        if tok in ("C!", "E!") or tok.startswith("D!"):
            ignored = True
            continue                                          # N7
        if tok.startswith("X") and 0x80 <= int(tok[1:], 16) <= 0x9F:
            out.append("Pfffd"); continue                     # N1
        if tok == "P7f":
            out.append("X7f"); continue                       # N2
        if tok == "E|5c":
            continue                                          # N4
        out.append(tok)
    return out, ignored


def norm_toe(line):
    out = []
    for tok in line.split():
        if tok.startswith("A:") or tok == "E|5c":
            continue                                          # N5, N4
        if tok.startswith("D"):
            k, d = tok[1:].split(":", 1)
            raw = bytes.fromhex(d)
            tok = "D" + k + ":" + bytes(b for b in raw if b < 0x7F).hex()  # N6
        out.append(tok)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=100000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--include", default=os.path.join(ROOT, "include"), help="the toe headers to test (another checkout's, to compare)")
    a = ap.parse_args()
    oracle, toe = build(a.include)
    r = random.Random(a.seed)
    recs = [(stream(r), r.randrange(1 << 32)) for _ in range(a.n)]
    blob = b"".join(struct.pack("<I", len(s)) + s + struct.pack("<I", seed) for s, seed in recs)
    vo = subprocess.run([oracle], input=blob, capture_output=True, check=True).stdout.decode().split("\n")
    to = subprocess.run([toe], input=blob, capture_output=True, check=True).stdout.decode().split("\n")
    bad, skipped = 0, 0
    for i, (s, _) in enumerate(recs):
        v, ign = norm_vte(vo[i])
        t = norm_toe(to[i])
        if ign or not scope(s):
            skipped += 1
            continue
        if v != t:
            bad += 1
            if bad <= 8:
                k = next((j for j in range(min(len(v), len(t))) if v[j] != t[j]), min(len(v), len(t)))
                print(f"DIFF #{i}: {s!r}\n  vte {' '.join(v[max(0, k - 3):k + 4])}\n  toe {' '.join(t[max(0, k - 3):k + 4])}")
    print(f"{a.n} streams, {a.n - skipped} compared ({skipped} outside the common subset), {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
